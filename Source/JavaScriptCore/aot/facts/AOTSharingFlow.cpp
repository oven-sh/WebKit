/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharingFlow.h"

#if ENABLE(AOT)

#include "PropertyName.h"

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

// What these three load is handed no objects.
bool mayLoadAddon(const BuiltinTable& builtins, const UnseenCodeRecord& load)
{
    return std::ranges::none_of(std::array { "BunFfiCFunction"_s, "BunFfiDlopen"_s, "BunFfiLinkSymbols"_s }, [&](ASCIILiteral token) { return builtins.tokenOf(BuiltinID(load.builtin)) == token; });
}

Flow::Flow(const Facts& facts, const Limits& limits)
    : facts(facts)
    , program(facts.program())
    , builtins(program.builtins())
    , mayRunUnseenCode(facts.unseenCodeCanRun() || std::ranges::any_of(facts.loadsOfMachineCode(), [&](auto& load) { return mayLoadAddon(builtins, load); }))
    , m_limits(limits)
{
    m_positionsOfBuiltins.fill(numberOfNamedBuiltins, builtins.builtinCount());
    for (uint16_t position = 0; position < numberOfNamedBuiltins; ++position)
        m_positionsOfBuiltins[NamedBuiltin(position).index()] = position;
    size_t next = 0;
    for (ASCIILiteral name : { "undefined"_s, "null"_s, "true"_s, "false"_s })
        m_namesOfOddPrimitives[next++] = program.strings.find(byteCast<uint8_t>(name.span()));
    if (StringID name = program.strings.find(byteCast<uint8_t>("prepareStackTrace"_span)))
        m_keyOfStackTraceHook = keyOf(name);
    for (ObjectKind kind : { ObjectKind::Number, ObjectKind::String, ObjectKind::OrdinaryString, ObjectKind::Symbol, ObjectKind::Unknown, ObjectKind::UnknownProperty, ObjectKind::Unknown, ObjectKind::UnknownProperty, ObjectKind::UnknownProperty })
        newObject(kind);
    m_number = newConstant({ numberObject });
    m_string = newConstant({ stringObject });
    m_ordinaryString = newConstant({ ordinaryStringObject });
    m_primitives = newConstant({ numberObject, stringObject, symbolObject });
    m_unknown = newConstant({ unknownObject });
    m_localValue = newConstant({ localObject });
    for (Node* node : { &m_escaped, &m_exposed, &m_threads, &m_errors, &m_climbsFromUnknown, &m_takesAnyNameFromUnknown, &m_leaksWayToThreads, &m_hooksStackTraces, &m_threadsChangeErrorsOfEngine, &m_mayFindThreadUnseen, &m_showsCurrentThread, &m_threadsRunAnywhere })
        *node = newUnboundedNode();
    for (Object* object : { &m_writesToUnknown, &m_writesToPrototypes, &m_writesOfLibrary, &m_takenFromUnknown, &m_deletedFrom, &m_aboveUnknown, &m_maybeAboveUnknown })
        *object = newObject(ObjectKind::Plain);
    variables.grow(program.variables.size());
    bodiesOfModules.grow(program.modules.size());

    unknownCode = newActivation({ }, Side::Main, { });
    unknownStep = newStep(unknownCode, { }, 0, m_escaped);
    m_escapedIndirectly = newUnboundedNode();
    watch(m_escapedIndirectly, [this](Object object) { raiseReach(object, Reach::Escaped); });
    for (Reach reach : { Reach::Exposed, Reach::Escaped }) {
        watch(reach == Reach::Escaped ? m_escaped : m_exposed, [this, reach](Object object) {
            at(object).escapesDirectly = true;
            raiseReach(object, reach);
        });
    }

    for (BuiltinID prototype : std::initializer_list<BuiltinID> { Builtins::NumberPrototype, Builtins::BooleanPrototype, Builtins::BigIntPrototype })
        add(willStoreIn(numberObject, Slot::Prototype), objectOf(prototype));
    for (Object string : { stringObject, ordinaryStringObject }) {
        add(willStoreIn(string, Slot::Prototype), objectOf(Builtins::StringPrototype));
        add(willStoreIn(string, Key::element()), ordinaryStringObject);
    }
    add(willStoreIn(symbolObject, Slot::Prototype), objectOf(Builtins::SymbolPrototype));

    for (Side side : { Side::Main, Side::Thread }) {
        Object error = allocateInstance(unknownStep, BuiltinClasses::Error, static_cast<uint32_t>(side));
        at(error).side = side;
        for (unsigned index = 0; index < builtins.classCount(); ++index) {
            const BuiltinClass& below = builtins.at(BuiltinClassID(index));
            if (below.parent == BuiltinClasses::Error && below.origin == BuiltinOrigin::Engine && below.prototype)
                add(willStoreIn(error, Slot::Prototype), objectOf(below.prototype));
        }
        m_errorsOfEngine[static_cast<size_t>(side)] = nodeOf(error);
    }
    for (unsigned index = 0; index < builtins.builtinCount(); ++index) {
        BuiltinID id(index);
        const Builtin& entry = builtins.at(id);
        if (entry.name && isObjectKind(entry.kind) && builtins.canonicalID(id) != id)
            flow(foundIn(m_takenFromUnknown, keyOf(entry.name), Depth::Own), passesForUnknown(objectOf(id)));
        // The host throws errors of its own classes too. They differ once the program adds to those.
        if (entry.origin == BuiltinOrigin::Host && entry.inheritsFrom == Builtins::ErrorPrototype) {
            whenFilled(storedKeysOf(objectOf(id)), [this, id] {
                for (Node error : m_errorsOfEngine)
                    add(willStoreIn(objectsOf(error)[0], Slot::Prototype), objectOf(id));
            });
        }
    }
    m_mainThread = stale(newInstance(unknownStep, BuiltinClasses::Thread));
    whenFilled(m_threadsRunAnywhere, [this] { flow(m_mainThread, m_threads); });
    Node currentForUnknownCode = newUnboundedNode();
    flow(m_mainThread, currentForUnknownCode);
    whenFilled(m_threadsRunAnywhere, [=, this] { flow(m_threads, currentForUnknownCode); });
    // Any unknown code may read Thread.current. So either the Thread objects escape, or the getter returns a stand-in.
    whenFilled(m_showsCurrentThread, [=, this] {
        flow(currentForUnknownCode, m_escaped);
        raise(m_hooksLibrary);
    });
    // These are not for safety. They spare the stand-in to programs that are likely to notice it.
    flow(m_mayFindThreadUnseen, m_showsCurrentThread);
    whenFilled(m_climbsFromUnknown, [=, this] {
        flow(foundIn(m_takenFromUnknown, keyOf(builtins.at(Builtins::ThreadCurrent).name), Depth::Own), m_showsCurrentThread);
        watch(currentForUnknownCode, [this](Object thread) {
            watch(storedKeysOf(thread), [this](Object place) {
                if (places[place.index()].key.isProperty())
                    raise(m_showsCurrentThread);
            });
        });
    });

    for (const BuiltinMarkedEntry& entry : builtins.marked(BuiltinMark::MayLayListenerForUncaughtExceptions)) {
        const BuiltinUseRecord* use = findFactRow(facts.builtinUses(), entry.builtin.index(), &BuiltinUseRecord::builtin);
        mayListenForUncaught |= use && hasFlag(use->uses, BuiltinUse::Called);
    }
    // With --unhandled-rejections the library warns of them. A Worker calls custom inspect methods, which printerOf() does not follow.
    bool hostListens = isSeenToStartWorker() || std::ranges::any_of(program.builtinsUsedAtStart, [&](auto& use) { return builtins.tokenOf(use.builtin) == "WarningsOfRejections"_s; });
    whenFilled(m_climbsFromUnknown, [this] {
        watch(storedKeysOf(m_writesToUnknown), [this](Object place) { add(willStoreIn(m_writesToPrototypes, places[place.index()].key), unknownProperty); });
    });
    whenFilled(m_leaksWayToThreads, [this] { flow(m_climbsFromUnknown, m_mayFindThreadUnseen); });
    // Also filled by whatever spells the name.
    for (Key key : { Key::anyText(), Key::anyOrdinaryText() })
        flow(select({ }, storedIn(objectOf(Builtins::Error), key), [](auto& data) { return data.isFunction() || data.kind == ObjectKind::Unknown; }), m_hooksStackTraces);
    whenFilled(m_hooksStackTraces, [this] {
        flow(m_errors, m_escaped);
        watch(m_errors, [this](Object error) {
            if (at(error).isMadeByProgram())
                letThreadsSeeEscapeOf(error);
        });
    });
    mayListenForUncaught |= hostListens || mayRunUnseenCode;
    for (const Module& module : program.modules) {
        BuiltinID entry = module.runtimeModule ? builtins.namespaceOf(module.runtimeModule) : BuiltinID();
        mayHookModulesForThreads |= entry && builtins.has(BuiltinMark::HooksModulesForThreads, entry) && (!module.body || facts.mayBeReached(module.body));
    }
    prepareLocalCode();
    if (hostListens)
        raise(m_hasListeners);
    if (mayRunUnseenCode) {
        add(m_hooksStackTraces, unknownObject);
        add(m_climbsFromUnknown, unknownObject);
        didWriteToUnknown(Slot::Prototype);
        add(m_mayFindThreadUnseen, unknownObject);
        if (std::ranges::any_of(facts.unseenCode(), loadsCodeFromDisk)) {
            add(m_escaped, objectOf(Builtins::Thread));
            mayRunUnknownCodeAtStartUp = true;
        }
    }
    findWritesOfLibrary();
    followModules();
}

bool Flow::solve()
{
    while (!m_cannotFollow && spend(1)) {
        if (!m_lateSubscribers.isEmpty()) {
            auto [subscriber, set, count] = m_lateSubscribers.takeFirst();
            spend(count);
            for (uint32_t i = 0; i < count; ++i)
                m_handlers[subscriber.handler](m_sets[set].members[i], subscriber.context);
        } else if (!m_changedSets.isEmpty()) {
            Set& set = m_sets[m_changedSets.takeFirst()];
            set.isQueued = false;
            uint32_t end = set.members.size();
            uint32_t first = std::exchange(set.numberTold, end);
            size_t numberOfSubscribers = set.subscribers.size();
            spend((end - first) * (set.successors.size() + numberOfSubscribers));
            for (uint32_t successor : set.successors) {
                for (uint32_t i = first; i < end; ++i)
                    addToSet(successor, set.members[i]);
            }
            for (size_t index = 0; index < numberOfSubscribers; ++index) {
                Subscriber subscriber = set.subscribers[index];
                for (uint32_t i = first; i < end; ++i)
                    m_handlers[subscriber.handler](set.members[i], subscriber.context);
            }
        } else if (!m_bodiesToFollow.isEmpty())
            followBody(m_bodiesToFollow.takeFirst());
        else if (!followModulesThatNothingLoads() && !followUnseenStartsOfThreads())
            return true;
    }
    return false;
}

// Sets.

// Work stands for memory as well as time.
static constexpr unsigned workOfAllocation = 16;

Node Flow::newNode(Step step, bool isCoarse)
{
    spend(workOfAllocation);
    m_sets.append(Set { });
    m_sets.last().isCoarse = isCoarse;
    NodeData data;
    data.set = m_sets.size() - 1;
    data.step = step;
    nodes.append(data);
    return Node(nodes.size() - 1);
}

Node Flow::newUnboundedNode()
{
    Node node = newNode();
    m_sets.last().isUnbounded = true;
    return node;
}

Node Flow::newConstant(std::initializer_list<Object> members)
{
    Node node = newNode();
    Set& set = m_sets.last();
    set.members = members;
    set.numberTold = members.size();
    set.numberMadeByProgram = std::ranges::count_if(members, [&](Object member) { return at(member).isMadeByProgram(); });
    set.isConstant = true;
    return node;
}

Node Flow::alias(Node node, Step step)
{
    if (!node)
        return { };
    NodeData data;
    data.set = at(node).set;
    data.step = step;
    data.literal = at(node).literal;
    data.isNeverNullish = at(node).isNeverNullish;
    nodes.append(data);
    Node result(nodes.size() - 1);
    follows(node, result);
    return result;
}

Node Flow::stale(Node node)
{
    Node result = alias(node, { });
    if (result)
        at(result).isStale = true;
    return result;
}

Node Flow::nodeOf(Object object)
{
    if (!at(object).self) {
        Node node = newConstant({ object });
        at(node).isStale = true;
        at(node).isNeverNullish = true;
        at(object).self = node;
    }
    return at(object).self;
}

Node Flow::born(Step step, Object object)
{
    NodeData data;
    data.set = at(nodeOf(object)).set;
    data.step = step;
    data.isNeverNullish = true;
    nodes.append(data);
    return Node(nodes.size() - 1);
}

Node Flow::join(Step step, std::initializer_list<Node> sources)
{
    Node result = newNode(step);
    for (Node source : sources)
        flow(source, result);
    return result;
}

Node Flow::select(Step step, Node source, WTF::Function<bool(const ObjectData&)>&& isWanted)
{
    if (!source)
        return { };
    Node result = newNode(step);
    at(result).isNeverNullish = true;
    follows(source, result);
    watch(source, [this, result, isWanted = WTF::move(isWanted)](Object object) {
        if (isWanted(at(object)))
            add(result, object);
    });
    return result;
}

void Flow::append(uint32_t index, Object member)
{
    Set& set = m_sets[index];
    RELEASE_ASSERT(!set.isConstant);
    set.members.append(member);
    if (!std::exchange(set.isQueued, true))
        m_changedSets.append(index);
}

void Flow::addToSet(uint32_t index, Object object)
{
    Set& set = m_sets[index];
    if (set.index ? set.index->get(object.index()) : set.members.contains(object))
        return;
    const ObjectData& data = at(object);
    constexpr size_t mostMembersIfCoarse = 8;
    set.holdsUnknown |= object == unknownObject;
    bool isFull = set.isCoarse ? set.holdsUnknown || set.members.size() >= mostMembersIfCoarse : set.members.size() >= m_limits.membersOfSet;
    if (isFull && data.kind > ObjectKind::UnknownProperty && !set.isUnbounded) {
        m_cannotFollow |= m_limits.givesUpOnFullSet && !set.isCoarse;
        add(m_escaped, object);
        // Only the Unknown object publishes what it hides.
        addToSet(index, unknownObject);
        if (data.isAccessor())
            addToSet(index, unknownProperty);
        return;
    }
    set.numberMadeByProgram += data.isMadeByProgram();
    append(index, object);
    if (set.index)
        set.index->set(object.index());
    else if (set.members.size() > std::max<size_t>(16, objects.size() / 64)) {
        set.index = makeUnique<BitVector>(objects.size());
        for (Object member : set.members)
            set.index->quickSet(member.index());
    }
}

void Flow::follows(Node earlier, Node later)
{
    if (!earlier || !later)
        return;
    const Set& set = m_sets[at(earlier).set];
    if (!set.isConstant || set.numberMadeByProgram)
        copies.append({ earlier, later });
}

void Flow::flow(Node from, Node to)
{
    if (!from || !to)
        return;
    follows(from, to);
    Set& source = m_sets[at(from).set];
    uint32_t target = at(to).set;
    if (at(from).set == target)
        return;
    if (!source.isConstant)
        source.successors.append(target);
    spend(source.numberTold + 2);
    for (uint32_t i = 0; i < source.numberTold; ++i)
        addToSet(target, source.members[i]);
}

uint32_t Flow::addHandler(Handler&& handler)
{
    spend(workOfAllocation);
    m_handlers.append(WTF::move(handler));
    return m_handlers.size() - 1;
}

void Flow::subscribe(Node node, uint32_t handler, Object context)
{
    Set& set = m_sets[at(node).set];
    spend(2);
    if (!set.isConstant)
        set.subscribers.append({ handler, context });
    if (set.numberTold)
        m_lateSubscribers.append({ { handler, context }, at(node).set, set.numberTold });
}

// Objects.

Object Flow::newObject(ObjectKind kind, Activation maker)
{
    ObjectData data;
    data.kind = kind;
    if (maker) {
        data.side = at(maker).side;
        data.isCoarse = at(maker).isCoarse;
    }
    objects.append(WTF::move(data));
    return Object(objects.size() - 1);
}

Object Flow::objectOf(BuiltinID id, ObjectKind kind)
{
    id = builtins.canonicalID(id);
    if (Object known = m_builtinObjects.get(id.index()))
        return known;
    Object object = newObject(kind);
    m_builtinObjects.add(id.index(), object);
    const Builtin& entry = builtins.at(id);
    at(object).builtin = id;
    at(object).isOfHost = entry.origin == BuiltinOrigin::Host || entry.flags.contains(BuiltinFlag::IsGlobalObject);
    if (kind == ObjectKind::Builtin) {
        // The table does not list all the members of these.
        at(object).mayHaveLazyMembers = entry.flags.contains(BuiltinFlag::IsGlobalObject) || (at(object).isOfHost && entry.kind == BuiltinKind::Namespace);
        for (BuiltinID member : builtins.membersOf(id))
            at(object).mayHaveLazyMembers |= builtins.at(member).origin == BuiltinOrigin::Host && builtins.at(member).flags.contains(BuiltinFlag::IsLazilyCreated);
        for (BuiltinID member : builtins.membersOf(id))
            at(object).enumeratesMembersOfEngine |= builtins.at(member).isAddedAsEnumerable && !at(object).hasMembersOfHost();
    }
    if (kind == ObjectKind::Builtin && entry.prototypeLink != BuiltinPrototypeLink::Null)
        add(storedIn(object, Slot::Prototype), entry.prototypeLink == BuiltinPrototypeLink::Builtin ? objectOf(entry.inheritsFrom) : unknownObject);
    return object;
}

// The getter and the setter of __proto__, as one function. The table has a row only for the property.
Object Flow::accessorsOfProto()
{
    if (!m_accessorsOfProto) {
        m_accessorsOfProto = newObject(ObjectKind::Builtin);
        at(m_accessorsOfProto).builtin = Builtins::ObjectPrototype__proto__;
        add(storedIn(m_accessorsOfProto, Slot::Prototype), objectOf(Builtins::FunctionPrototype));
    }
    return m_accessorsOfProto;
}

// A step makes one object of each sort, however often its models ask. That bounds models that feed on their own results.
Object Flow::allocate(Step step, ObjectKind kind, BuiltinID prototype, uint32_t tag)
{
    RELEASE_ASSERT(tag < 1 << 11);
    uint64_t word = wordOf(step.index(), tag << 21 | static_cast<uint32_t>(kind) << 16 | (prototype ? prototype.index() + 1 : 0));
    if (Object known = m_allocations.get(word))
        return known;
    Object object = newObject(kind, at(step).activation);
    m_allocations.add(word, object);
    if (prototype)
        add(willStoreIn(object, Slot::Prototype), objectOf(prototype));
    return object;
}

Object Flow::allocateInstance(Step step, BuiltinClassID id, uint32_t tag)
{
    const BuiltinClass& builtinClass = builtins.at(id);
    Object object = allocate(step, ObjectKind::Instance, builtinClass.prototype ? builtinClass.prototype : BuiltinID(Builtins::ObjectPrototype), tag);
    ObjectData& data = at(object);
    if (data.builtinClass)
        return object;
    data.builtinClass = id;
    data.isView = builtins.isSameOrSubclassOf(id, BuiltinClasses::TypedArray);
    data.isError = builtins.isSameOrSubclassOf(id, BuiltinClasses::Error);
    data.isOfHost = builtinClass.origin == BuiltinOrigin::Host && !data.isView;
    if (data.isView)
        add(willStoreIn(object, Key::element()), numberObject);
    if (builtinClass.definesCharactersOnNewInstances)
        add(willStoreIn(object, Key::element()), ordinaryStringObject);
    if (data.isView || data.is(BuiltinClasses::DataView))
        add(willStoreIn(object, Slot::Buffer), allocateInstance(step, BuiltinClasses::ArrayBuffer));
    if (data.isError) {
        add(m_errors, object);
        add(willStoreIn(object, Key::anyText()), numberObject);
        add(willStoreIn(object, Key::anyText()), stringObject);
    }
    return object;
}

Node Flow::newArray(Step step, Node elements, uint32_t tag)
{
    Node array = newInstance(step, BuiltinClasses::Array, tag);
    initialize(step, array, Key::element(), elements);
    return array;
}

Node Flow::newPlainData(Step step)
{
    constexpr uint32_t tag = 100;
    Node object = newPlain(step, tag);
    Node data = join(step, { object, m_number, m_string });
    flow(newArray(step, data, tag), data);
    initialize(step, object, Key::anyText(), data);
    return data;
}

Node Flow::newIteratorResult(Step step, Node value)
{
    constexpr uint32_t tag = 101;
    Node result = newPlain(step, tag);
    initialize(step, result, keyOf(BuiltinNames::value), value);
    initialize(step, result, keyOf(BuiltinNames::done), m_number);
    return result;
}

Object Flow::newClosure(FunctionID id, Activation maker)
{
    const Function& function = program.at(id);
    Object closure = newObject(ObjectKind::Closure, maker);
    at(closure).function = id;
    BuiltinID prototype = Builtins::FunctionPrototype;
    if (function.has(FunctionFlags::IsGenerator))
        prototype = function.has(FunctionFlags::IsAsync) ? Builtins::AsyncGeneratorFunctionPrototype : Builtins::GeneratorFunctionPrototype;
    else if (function.has(FunctionFlags::IsAsync))
        prototype = Builtins::AsyncFunctionPrototype;
    add(willStoreIn(closure, Slot::Prototype), objectOf(prototype));
    return closure;
}

Key Flow::keyOf(StringID text) const
{
    if (mayBeElementKey(program.nameClass(text)) || std::ranges::contains(m_namesOfOddPrimitives, text) || isTextOfLargeInteger(byteCast<Latin1Character>(program.strings[text])))
        return Key::element();
    return { Key::Kind::Text, Key::firstName + text.index() };
}

Key Flow::keyOf(PropertyKeyID id) const
{
    const PropertyKey& key = program.at(id);
    if (key.kind == PropertyKeyKind::Text)
        return keyOf(key.text);
    return { isSymbolKind(key.kind) ? Key::Kind::Symbol : Key::Kind::Private, Key::firstName + id.index() };
}

// For a name that the table of built-ins lacks. If the program lacks it too, only a wildcard finds the key.
Key Flow::keyNamed(ASCIILiteral name) const
{
    StringID text = program.strings.find(byteCast<uint8_t>(name.span()));
    return text ? keyOf(text) : keyOf(program.keyOfWordOnWhatSeesAccesses());
}

BuiltinName Flow::builtinNameOf(Key key) const
{
    if (!key.isProperty() || key.number() < Key::firstName)
        return { };
    uint32_t index = key.number() - Key::firstName;
    return key.kind() == Key::Kind::Text ? program.builtinName(StringID(index)) : program.builtinNameOf(PropertyKeyID(index));
}

bool Flow::isNameOnObjectPrototype(Key key) const
{
    BuiltinName name = builtinNameOf(key);
    return name && builtins.findOwnMember(Builtins::ObjectPrototype, name);
}

Place* Flow::findPlace(Object object, Key key)
{
    auto found = m_places.find(wordOf(object.index(), key.bits()));
    return found == m_places.end() ? nullptr : &places[found->value];
}

std::span<const Object> Flow::contentsOf(Object object, Key key)
{
    Place* place = findPlace(object, key);
    return objectsOf(place ? place->stored : Node());
}

uint32_t Flow::placeOf(Object object, Key key)
{
    auto added = m_places.add(wordOf(object.index(), key.bits()), places.size());
    uint32_t index = added.iterator->value;
    if (!added.isNewEntry)
        return index;
    ObjectData& data = at(object);
    Place place;
    place.key = key;
    place.stored = data.kind == ObjectKind::Frame || data.kind == ObjectKind::Outcome ? newUnboundedNode() : newNode({ }, data.isCoarse);
    places.append(place);
    data.places.append(index);

    if (data.kind == ObjectKind::Closure && key == keyOf(BuiltinNames::prototype)) {
        const Function& function = program.at(data.function);
        bool isGenerator = function.has(FunctionFlags::IsGenerator);
        if (isGenerator || (function.kind == FunctionKind::Plain && !function.has(FunctionFlags::IsAsync))) {
            Object prototype = newObject(ObjectKind::Plain);
            at(prototype).isFirstPrototypeOfFunction = true;
            at(prototype).side = data.side;
            at(prototype).layoutOfInstances = function.constructedClass;
            BuiltinID parent = Builtins::ObjectPrototype;
            if (isGenerator)
                parent = function.has(FunctionFlags::IsAsync) ? Builtins::AsyncGeneratorPrototype : Builtins::GeneratorPrototype;
            else
                flow(nodeOf(object), willStoreIn(prototype, keyOf(BuiltinNames::constructor)));
            add(willStoreIn(prototype, Slot::Prototype), objectOf(parent));
            add(willStoreIn(object, key), prototype);
        }
    }
    return index;
}

Node Flow::willStoreIn(Object object, Key key)
{
    uint32_t index = placeOf(object, key);
    Place& place = places[index];
    if (!std::exchange(place.isStoredTo, true)) {
        if (at(object).storedKeys)
            append(at(at(object).storedKeys).set, Object(index));
        for (Object world : { unknownObject, localObject })
            leakContents(object, place, world);
    }
    return place.stored;
}

Node Flow::storedKeysOf(Object object)
{
    ObjectData& data = at(object);
    if (!data.storedKeys) {
        if (data.kind == ObjectKind::Closure)
            placeOf(object, keyOf(BuiltinNames::prototype));
        data.storedKeys = newUnboundedNode();
        for (uint32_t index : data.places) {
            if (places[index].isStoredTo)
                append(at(data.storedKeys).set, Object(index));
        }
    }
    return data.storedKeys;
}

Node Flow::givenConstructorOf(Object object)
{
    if (!at(object).givenConstructor)
        at(object).givenConstructor = newNode();
    return at(object).givenConstructor;
}

Node Flow::lossOfConstructorOf(Object object)
{
    if (Node known = at(object).lossOfConstructor)
        return known;
    Node node = newNode();
    at(object).lossOfConstructor = node;
    if (!at(object).beginsWithConstructor())
        add(node, stringObject);
    else if (!at(object).layoutOfInstances && !(at(object).kind == ObjectKind::Builtin && builtins.findOwnMember(at(object).builtin, BuiltinNames::constructor)))
        watch(storedIn(object, Slot::Prototype), [this, node](Object prototype) { flow(lossOfConstructorOf(prototype), node); });
    return node;
}

void Flow::mayLoseConstructor(Object object)
{
    if (at(object).beginsWithConstructor() && !(at(object).kind == ObjectKind::Builtin && isConstantMember(object, keyOf(BuiltinNames::constructor))))
        add(lossOfConstructorOf(object), stringObject);
}

void Flow::setPrototype(Step step, Node base, Node prototype)
{
    store(step, base, Slot::Prototype, prototype, AccessKind::Reshape);
    // It may be null, which is not followed.
    watch(base, [this](Object object) {
        if (!at(object).layoutOfInstances)
            mayLoseConstructor(object);
    });
}

void Flow::didDelete(Node base, Key key)
{
    watch(base, [this, key](Object object) {
        if (at(object).kind == ObjectKind::Builtin || isUnknown(object))
            add(willStoreIn(m_deletedFrom, key), object);
    });
}

void Flow::didDeleteFrom(Node base)
{
    operandsOfDelete.append(base);
    watch(base, [this](Object object) {
        if (at(object).kind != ObjectKind::Instance)
            mayLoseConstructor(object);
    });
}

// Where an option leaves a member out, there is nothing to lock, and a lookup finds what its holder inherits.
static bool mayBeInheritedInstead(const BuiltinTable& builtins, BuiltinID member)
{
    // The mark on these two would change the code of programs without threads.
    if (member == Builtins::WebAssemblyMemoryPrototypeToFixedLengthBuffer || member == Builtins::WebAssemblyMemoryPrototypeToResizableBuffer)
        return true;
    // The target may be built without WebAssembly. Options::finalize() keeps the other globals in.
    return builtins.has(BuiltinMark::MayBeAbsent, member) && (builtins.at(member).holder != Builtins::GlobalThis || member == Builtins::WebAssembly);
}

static bool isLockedInPlace(const Facts& facts, BuiltinID member)
{
    const BuiltinTable& builtins = facts.program().builtins();
    if (mayBeInheritedInstead(builtins, member))
        return false;
    return builtins.at(member).mutability == BuiltinMutability::AlwaysLocked || builtins.isLocationOfLockedObject(member) || facts.builtinLocation(member) == BuiltinLocationState::Constant || facts.builtinMembersLockedAtStartUp().get(member.index())
        || facts.tables().globalsThatSharingLocks.get(member.index());
}

// Whether a built-in object has for good what the table says that it has under the key, be that nothing.
bool Flow::isConstantMember(Object object, Key key)
{
    BuiltinID holder = at(object).builtin;
    if (key.kind() == Key::Kind::Private)
        return false;
    if (builtins.at(holder).flags.contains(BuiltinFlag::IsLockedObject))
        return true;
    if (key == Slot::Prototype)
        return builtins.hasLockedPrototypeLink(holder);
    if (!key.isProperty())
        return true;
    if (key == Key::element())
        return builtins.closesIndexKeys(holder);
    BuiltinName name = builtinNameOf(key);
    if (!name)
        return false;
    if (BuiltinID member = builtins.findOwnMember(holder, name))
        return isLockedInPlace(facts, member);
    // Of those other names, the executable refuses only the ones in listNamesTakenForAbsent().
    bool isClosed = builtins.at(holder).flags.contains(BuiltinFlag::IsClosedToOtherNames) && name != BuiltinNames::prototype ? std::ranges::binary_search(builtins.closedKeysOf(holder), name) : builtins.isClosedKey(holder, name);
    return isClosed && (builtins.isSymbolName(name) || !program.isSomeNameOpenedOn(builtins.canonicalID(holder)));
}

// Filled if the program may store on a built-in under the key, or hands it to code that could.
Node Flow::seenWritesTo(Object object, Key key)
{
    Node seen = newUnboundedNode();
    flow(passesForUnknown(object), seen);
    for (Object writes : { m_writesToUnknown, m_writesToPrototypes })
        flow(foundIn(writes, key, Depth::Own), seen);
    watch(storedKeysOf(object), [=, this](Object place) {
        if (mayOverlap(places[place.index()].key, key))
            raise(seen);
    });
    return seen;
}

// Filled if a member that is not locked yet may be replaced. Otherwise the executable has to lock it.
Node Flow::staysOpen(BuiltinID member)
{
    if (!facts.sharingMayLock(member) || isSeenWritten(member) || mayBeInheritedInstead(builtins, member))
        return m_unknown;
    if (Node known = m_membersThatMayStayOpen.get(member.index()))
        return known;
    Object holder = objectOf(builtins.at(member).holder);
    // The console, which a module of the library exports. passesForUnknown() says that of the host's objects.
    if (at(holder).hasMembersOfHost() && !at(holder).isOfHost)
        return m_unknown;
    Key key = keyOf(builtins.at(member).name);
    Node replacements = seenWritesTo(holder, key);
    m_membersThatMayStayOpen.add(member.index(), replacements);
    watch(foundIn(m_deletedFrom, key, Depth::Own), [=, this](Object object) {
        if (object == holder)
            raise(replacements);
        else if (isUnknown(object))
            flow(m_climbsFromUnknown, replacements);
    });
    return replacements;
}

BitVector Flow::membersToLock()
{
    BitVector members = facts.tables().globalsThatSharingLocks;
    for (auto& [member, replacements] : m_membersThatMayStayOpen) {
        if (objectsOf(replacements).empty())
            members.set(member);
    }
    return members;
}

bool Flow::isSeenWritten(BuiltinID member) const
{
    const BuiltinUseRecord* use = findFactRow(facts.builtinUses(), member.index(), &BuiltinUseRecord::builtin);
    return use && hasFlag(use->uses, BuiltinUse::Written);
}

void Flow::addBuiltinMember(BuiltinID member, Node found)
{
    const Builtin& entry = builtins.at(member);
    bool isOwn = entry.flags.contains(BuiltinFlag::IsOwnPropertyOfInstances);
    if (isObjectKind(entry.kind))
        add(found, objectOf(member));
    else if (entry.origin == BuiltinOrigin::Engine && isOwn) {
        for (const BuiltinOverload& overload : builtins.overloadsOf(member))
            addPrimitivesOf(typeOf(overload.result.type), found);
    } else
        add(found, objectOf(member, ObjectKind::BuiltinAccessor));

    // An error need not have a message or a cause of its own.
    bool mayBeInherited = !m_limits.assumesNothingAdded && (entry.name == BuiltinNames::message || entry.name == BuiltinNames::cause);
    if ((isOwn && !mayBeInherited) || isLockedInPlace(facts, member))
        return;
    if (m_limits.assumesNothingAdded && entry.mutability == BuiltinMutability::ChangesOnItsOwn && !isObjectKind(entry.kind) && member != Builtins::ThreadCurrent && !isSeenWritten(member))
        return;
    whenFilled(staysOpen(member), [this, found] { add(found, unknownProperty); });
}

// Whether the lookup ends here.
bool Flow::findBuiltinMembers(Object object, Key key, Node found)
{
    if (object == m_accessorsOfProto)
        return false;
    BuiltinID holder = at(object).builtin;
    const Builtin& entry = builtins.at(holder);
    bool listsAll = entry.flags.contains(BuiltinFlag::ListsAllMembers) && !(at(object).isOfHost && entry.kind == BuiltinKind::Namespace);
    if (BuiltinName name = builtinNameOf(key)) {
        if (BuiltinID member = builtins.findOwnMember(holder, name)) {
            addBuiltinMember(member, found);
            // A static that is not locked yet either will be, or has been found as unknown too.
            return isLockedInPlace(facts, member) || !listsAll || entry.kind == BuiltinKind::Constructor;
        }
    }
    bool isInherited = entry.flags.contains(BuiltinFlag::ListsAllMembers) && entry.inheritsFrom && builtinNameOf(key) && builtins.findOwnMember(entry.inheritsFrom, builtinNameOf(key));
    if (!listsAll && !(isInherited && tellsLibraryApart()) && !isConstantMember(object, key)) {
        add(found, unknownProperty);
        if (key.isTextWildcard() && at(object).isOfHost)
            raise(m_leaksHost);
        if (key.isTextWildcard() && entry.flags.contains(BuiltinFlag::IsGlobalObject))
            add(m_mayFindThreadUnseen, unknownObject);
        return true;
    }
    if (key.isWildcard()) {
        for (BuiltinID member : builtins.membersOf(holder)) {
            BuiltinName name = builtins.at(member).name;
            if (name && matches(key, keyOf(name)))
                addBuiltinMember(member, found);
        }
    }
    return false;
}

void Flow::addWritesToPrototypes(Object object, Key key, Node found)
{
    if (at(object).kind == ObjectKind::Variable)
        return;
    auto addWrites = [=, this](Object writes) { flow(key == Slot::Prototype ? storedIn(writes, Key::anyText()) : foundIn(writes, key, Depth::Own), found); };
    addWrites(m_writesToPrototypes);
    // The Unknown object may be any built-in, and unknown code may add to any.
    if (at(object).kind == ObjectKind::Builtin) {
        addWrites(m_writesToUnknown);
        if (!m_limits.assumesNothingAdded && key.kind() != Key::Kind::Private && !(builtinNameOf(key) && builtins.findOwnMember(at(object).builtin, builtinNameOf(key))))
            add(found, unknownProperty);
    }
    if (at(object).kind == ObjectKind::Plain)
        return;
    watch(passesForUnknown(object), [=, this](Object world) {
        addWrites(m_writesToUnknown);
        // whenLibraryMayWriteTo() decides that for a callback.
        if (world != localObject)
            addWrites(m_writesOfLibrary);
    });
}

bool Flow::isOwnLength(Object object, Key key)
{
    return key == keyOf(BuiltinNames::length) && (isString(object) || at(object).is(BuiltinClasses::Array));
}

Node Flow::foundIn(Object object, Key key, Depth depth)
{
    if (object == unknownObject)
        return nodeOf(unknownProperty);
    if (object == localObject)
        return nodeOf(localProperty);
    ObjectData& data = at(object);
    if (data.entry)
        return nodeOf(libraryProperty);
    Place& place = places[placeOf(object, key)];
    if (!key.isProperty() && key != Slot::Prototype && key.kind() != Key::Kind::Private)
        return place.stored;
    Node& kept = place.found[static_cast<size_t>(depth)];
    if (kept)
        return kept;
    // Only a node that the program takes them into lets them escape for their number.
    Node found = key.isWildcard() ? newUnboundedNode() : newNode();
    kept = found;

    if (isOwnLength(object, key)) {
        add(found, numberObject);
        return found;
    }
    bool isBuiltin = data.kind == ObjectKind::Builtin;
    // See isNameTakenForElement(). A view can still inherit under those names.
    bool isConstant = isBuiltin ? isConstantMember(object, key) : data.isView && key == Key::element();
    if (key.isWildcard()) {
        watch(storedKeysOf(object), [this, key, found](Object index) {
            if (matches(key, places[index.index()].key))
                flow(places[index.index()].stored, found);
        });
    } else {
        flow(place.stored, found);
        if (key.isProperty() && !isConstant)
            flow(storedIn(object, key.wildcard()), found);
        if (matches(Key::anyOrdinaryText(), key) && !isConstant)
            flow(storedIn(object, Key::anyOrdinaryText()), found);
    }
    if (isBuiltin ? !isConstant : data.reach == Reach::Exposed || data.localReach == Reach::Exposed)
        addWritesToPrototypes(object, key, found);
    if (!key.isProperty())
        return found;
    // Unlike other members of the engine's, this one leads to objects of the program.
    if (isBuiltin && data.builtin == Builtins::Thread && key.isTextWildcard())
        addBuiltinMember(Builtins::ThreadCurrent, found);
    bool isEnumerated = data.enumeratesMembersOfEngine && key.isTextWildcard();
    if (isBuiltin && (depth == Depth::Own || depth == Depth::Chain || isEnumerated) && findBuiltinMembers(object, key, found))
        return found;
    if (depth <= Depth::Own || (data.is(BuiltinClasses::RegExp) && key == keyOf(BuiltinNames::lastIndex))) {
        // Such as a length or a name, which the table has on the prototype.
        if (key.kind() == Key::Kind::Text && (!key.isWildcard() || depth == Depth::Own) && key != Key::element() && data.kind != ObjectKind::Plain)
            flow(m_primitives, found);
        return found;
    }
    watch(storedIn(object, Slot::Prototype), [this, key, depth, found](Object prototype) {
        if (at(prototype).isPrimitive())
            return;
        flow(stale(foundIn(prototype, key, depth)), found);
        if (at(prototype).isMadeByProgram())
            flow(changesByUnknownCode(prototype, Side::Main), found);
    });
    return found;
}

Node Flow::changesByUnknownCode(Object object, Side side)
{
    ObjectData& data = at(object);
    Node& node = data.changesByUnknownCode[static_cast<size_t>(data.side == Side::Main ? Side::Main : side)];
    if (!node)
        node = newNode();
    return node;
}

Node Flow::passesForUnknown(Object object)
{
    ObjectData& data = at(object);
    if (!data.passesForUnknown) {
        data.passesForUnknown = newNode();
        if (BuiltinName name = data.builtin ? builtins.at(data.builtin).name : BuiltinName())
            flow(foundIn(m_takenFromUnknown, keyOf(name), Depth::Own), data.passesForUnknown);
        // A module of the library may export it.
        if (data.builtin && data.isOfHost && data.builtin != Builtins::GlobalThis && builtins.at(data.builtin).kind != BuiltinKind::Prototype && !tellsLibraryApart())
            raise(data.passesForUnknown);
    }
    return data.passesForUnknown;
}

// Unknown code.

bool Flow::mayBeWrittenAsUnknown(Object object)
{
    return (m_hasWrittenToUnknown && !objectsOf(m_climbsFromUnknown).empty()) || !objectsOf(at(object).passesForUnknown).empty();
}

// A new prototype is as good as a write under every key.
void Flow::didWriteToUnknown(Key key)
{
    m_hasWrittenToUnknown = true;
    if (key)
        add(willStoreIn(m_writesToUnknown, key == Slot::Prototype ? Key::anyText() : key), unknownProperty);
    if (key != Slot::Prototype)
        return;
    add(willStoreIn(m_writesToUnknown, Key::anySymbol()), unknownProperty);
    didStoreObjectInUnknown(unknownObject, key);
}

bool Flow::letThreadsSeeEscapeOf(Object object)
{
    Node changes = changesByUnknownCode(object, Side::Thread);
    if (std::ranges::contains(objectsOf(changes), unknownProperty))
        return false;
    add(changes, unknownProperty);
    return true;
}

bool Flow::letThreadsRunAnywhere()
{
    if (!objectsOf(m_threadsRunAnywhere).empty())
        return false;
    add(m_threadsRunAnywhere, unknownObject);
    return true;
}

bool Flow::letThreadsSeeEveryEscape()
{
    if (std::exchange(threadsSeeEveryEscape, true))
        return false;
    for (uint32_t index = 0; index < objects.size(); ++index) {
        if (objects[index].reach == Reach::Escaped)
            letThreadsSeeEscapeOf(Object(index));
    }
    return true;
}

// A bound function stands for its target, as it does for the check in the constructor of Thread.
Vector<Object> Flow::withoutBindings(std::span<const Object> functions)
{
    Vector<Object> found(functions);
    auto isBound = [&](Object object) { return at(object).kind == ObjectKind::BoundFunction && !contentsOf(object, Slot::Target).empty(); };
    for (size_t index = 0; index < found.size(); ++index) {
        if (!isBound(found[index]))
            continue;
        for (Object target : contentsOf(found[index], Slot::Target))
            found.appendIfNotContains(target);
    }
    found.removeAllMatching(isBound);
    return found;
}

std::optional<Vector<FunctionID>> Flow::onlyEntriesOfThreads()
{
    if (unknownCodeStartsThreads)
        return std::nullopt;
    Vector<FunctionID> entries;
    for (Node start : m_entriesOfThreads) {
        Vector<Object> functions = withoutBindings(objectsOf(start));
        auto mayStart = [&](BuiltinID id) { return functions.containsIf([&](Object object) { return at(object).builtin == id; }); };
        // `jobs[name]` may find every member of Object.prototype, and those are not worth giving up the list for.
        bool isFromTable = mayStart(Builtins::ObjectPrototypeToLocaleString) && mayStart(Builtins::ObjectPrototypeIsPrototypeOf);
        for (Object object : functions) {
            const ObjectData& data = at(object);
            if (isFromTable && data.kind == ObjectKind::Builtin && (data.builtin == Builtins::Object || data.builtin == Builtins::ObjectPrototype || builtins.at(data.builtin).holder == Builtins::ObjectPrototype))
                continue;
            if (data.function)
                entries.appendIfNotContains(data.function);
            else if (data.isFunction() || data.kind == ObjectKind::Builtin || isUnknown(object))
                return std::nullopt;
        }
    }
    return entries;
}

// Unknown code may have Thread by ways that the flow does not know, such as an addon or the target of a global event.
// So each start that it could make is either followed here or refused at run time.
bool Flow::followUnseenStartsOfThreads()
{
    if (unknownCodeStartsThreads)
        return false;
    std::optional<Vector<FunctionID>> entries = onlyEntriesOfThreads();
    // Nearly every large program has some way to Function or to the global object that it does not use for this.
    if (!entries || (!objectsOf(m_mayFindThreadUnseen).empty() && (entries->isEmpty() || m_spellsThread))) {
        didLeakBuiltin(Builtins::Thread);
        return true;
    }
    auto isListed = [&](Object object) { return entries->contains(at(object).function); };
    auto isAdmitted = [&](Object object) { return at(object).kind == ObjectKind::BoundFunction ? withoutBindings(singleElementSpan(object)).containsIf(isListed) : isListed(object); };
    bool hasFoundMore = false;
    for (uint32_t index = 0; index < objects.size(); ++index) {
        if (objects[index].reach == Reach::Followed || !isAdmitted(Object(index)) || m_entriesOfUnknownCode.set(index))
            continue;
        hasFoundMore = true;
        callModel(objectOf(Builtins::Thread), BuiltinCallMode::Construct, { unknownStep, { }, { nodeOf(Object(index)) }, m_unknown, nodeOf(objectOf(Builtins::Thread)), m_escaped });
    }
    return hasFoundMore;
}

void Flow::raiseReach(Object object, Reach reach)
{
    if (object == m_maybeAboveUnknown) {
        if (reach != Reach::Escaped)
            return;
        watch(storedKeysOf(m_writesOfLibrary), [this](Object place) { didWriteToUnknown(places[place.index()].key); });
        raise(m_storesObjectInUnknown);
        return;
    }
    if (object == m_aboveUnknown) {
        if (reach == Reach::Escaped)
            didWriteToUnknown(Slot::Prototype);
        return;
    }
    ObjectData& data = at(object);
    if (data.entry)
        return didLoseValueOfLibrary(object, reach);
    if (object == localObject) {
        localCodeEscapes = true;
        addEdge(unknownStep, localCode, EdgeKind::Call);
        addEdge(localStep, unknownCode, EdgeKind::Call);
    }
    if (data.kind == ObjectKind::Builtin)
        mayBeInheritedByUnknown(data.builtin);
    if (data.kind == ObjectKind::Builtin && reach == Reach::Escaped)
        didLeakBuiltin(data.builtin);
    // Unknown code can hand out, and store on, whatever its operands lead to, be it by a prototype or a constructor.
    if (m_limits.assumesNothingAdded ? data.kind == ObjectKind::Instance : data.kind != ObjectKind::Variable)
        reach = Reach::Escaped;
    if (data.kind < ObjectKind::Variable || data.reach >= reach)
        return;
    bool wasFollowed = std::exchange(data.reach, reach) == Reach::Followed;
    if (reach == Reach::Escaped)
        add(changesByUnknownCode(object, Side::Main), unknownProperty);
    if (reach == Reach::Escaped && threadsSeeEveryEscape)
        letThreadsSeeEscapeOf(object);
    didRaiseReach(object, reach, unknownObject);
    if (!wasFollowed)
        return;
    if (data.isFunction()) {
        Call call { unknownStep, m_unknown, { }, m_unknown, { }, m_escaped, true };
        callObject(object, nodeOf(object), call);
    } else if (data.coroutine)
        addEdge(unknownStep, data.coroutine, EdgeKind::Call);
    else if (data.is(BuiltinClasses::Thread))
        add(m_leaksWayToThreads, unknownObject);
}

void Flow::didRaiseReach(Object object, Reach reach, Object world)
{
    const ObjectData& data = at(object);
    for (size_t i = 0; i < data.places.size(); ++i) {
        const Place& place = places[data.places[i]];
        if (place.isStoredTo)
            leakContents(object, place, world);
        for (Node found : place.found) {
            if (found && reach == Reach::Exposed)
                addWritesToPrototypes(object, place.key, found);
        }
    }
}

void Flow::leakContents(Object object, const Place& place, Object world)
{
    const ObjectData& data = at(object);
    Node contents = place.stored;
    bool isLocal = world == localObject;
    if (data.kind == ObjectKind::Builtin && !isLocal) {
        bool mayReplaceMember = std::ranges::any_of(builtins.membersOf(data.builtin), [&](BuiltinID member) {
            return ((place.key.isWildcard() && builtins.at(member).name && matches(place.key, keyOf(builtins.at(member).name))) || builtins.at(member).name == builtinNameOf(place.key)) && !isLockedInPlace(facts, member);
        });
        // The library reads no name that the program has made up on an object that nothing inherits from.
        bool isOutOfTheWay = data.isOfHost && builtins.at(data.builtin).kind == BuiltinKind::Namespace && !builtinNameOf(place.key) && !mayReplaceMember && place.key != Slot::Prototype;
        flow(contents, tellsLibraryApart() && !isOutOfTheWay ? m_keptByLibrary : m_escaped);
        if (Key key = place.key; tellsLibraryApart() && data.builtin != Builtins::GlobalThis)
            whenFilled(select({ }, contents, [key](auto& data) { return !data.isPrimitive() && (key != Slot::Prototype || data.kind != ObjectKind::Builtin); }), [=, this] { add(willStoreIn(m_writesToBuiltins, key == Slot::Prototype ? Key::anyText() : key), unknownProperty); });
        return;
    }
    Reach reach = isLocal ? data.localReach : data.reach;
    if (reach == Reach::Followed || place.key.kind() == Key::Kind::Capture || place.key == Slot::Frame)
        return;
    Node exposed = isLocal ? m_locallyExposed : m_exposed;
    Node escaped = isLocal ? m_local : m_escaped;
    if (place.key == Slot::Prototype)
        flow(contents, exposed);
    else if (reach == Reach::Escaped || data.kind == ObjectKind::Variable)
        flow(contents, isLocal || place.key == Slot::PerThreadValue ? escaped : m_escapedIndirectly);
    else if (data.kind == ObjectKind::Closure && (place.key == keyOf(BuiltinNames::prototype) || place.key == Slot::Target))
        flow(contents, exposed);
    else {
        watch(contents, [=, this, isTaken = data.isAccessor() ? passesForUnknown(object) : foundIn(m_takenFromUnknown, place.key, Depth::Own)](Object content) {
            if (at(content).kind != ObjectKind::Closure && !at(content).isAccessor())
                return add(escaped, content);
            add(exposed, content);
            flow(isTaken, passesForUnknown(content));
            // Unknown code asks a class for its species or its name, and so hands it to the getter.
            if (at(object).kind == ObjectKind::Closure && at(content).isAccessor()) {
                watch(storedIn(content, Slot::Target), [=, this](Object getter) {
                    if (at(getter).function && !program.at(at(getter).function).thisParameterIndex())
                        return;
                    if (isLocal)
                        raiseLocalReach(object, Reach::Escaped);
                    else
                        add(m_escaped, object);
                });
            }
        });
    }
}

static bool writesAnyProperty(BuiltinID id)
{
    return std::ranges::contains(std::initializer_list<BuiltinID> { Builtins::ObjectAssign, Builtins::ObjectDefineProperty, Builtins::ObjectDefineProperties, Builtins::ObjectSetPrototypeOf, Builtins::ObjectPrototype__proto__,
        Builtins::Reflect, Builtins::ReflectSet, Builtins::ReflectDefineProperty, Builtins::ReflectSetPrototypeOf }, id);
}

// The library climbs to prototypes only to read them. But it writes to its operands, which the program may have taken from there.
void Flow::findWritesOfLibrary()
{
    auto writes = [&](Key key) { add(willStoreIn(m_writesOfLibrary, key), unknownProperty); };
    // By the methods of arrays.
    writes(Key::element());
    bool writesAnyName = false;
    for (uint32_t index = 0; index < program.functions.size(); ++index) {
        FunctionID id(index);
        const BodyIndex* body = facts.bodies().find(id);
        if (!body || !isOfLibrary(id) || !facts.mayBeReached(id) || !program.at(program.at(id).module).body)
            continue;
        spend(writesAnyName ? 0 : body->numberOfValues());
        for (uint32_t number = 0; number < body->numberOfValues(); ++number) {
            BodyValue value = body->value(ValueID(number));
            Opcode opcode = value.opcode();
            auto isNamed = [&](std::initializer_list<BuiltinName> names) { return std::ranges::contains(names, builtinNameOf(keyOf(value.key()))); };
            if (opcode == Opcode::ElemSet || opcode == Opcode::ElemDefine || (opcode == Opcode::Builtin && writesAnyProperty(value.builtin()))
                || (opcode == Opcode::PropGet && isNamed({ BuiltinNames::assign, BuiltinNames::defineProperty, BuiltinNames::defineProperties, BuiltinNames::setPrototypeOf }))) {
                writes(Key::anyText());
                writes(Key::anySymbol());
                if (!tellsLibraryApart())
                    return;
                writesAnyName = true;
            }
            if (opcode != Opcode::PropSet && opcode != Opcode::PropDefine)
                continue;
            if (opcode == Opcode::PropSet)
                m_namesWrittenByLibrary.add(keyOf(value.key()).bits());
            if (!writesAnyName)
                writes(keyOf(value.key()));
        }
    }
}

// Thread.current can be read of a subclass, without a climb.
void Flow::mayBeInheritedByUnknown(BuiltinID id)
{
    if (id == Builtins::Thread)
        flow(foundIn(m_takenFromUnknown, keyOf(builtins.at(Builtins::ThreadCurrent).name), Depth::Own), m_showsCurrentThread);
}

void Flow::didLeakBuiltin(BuiltinID id)
{
    const Builtin& entry = builtins.at(id);
    add(passesForUnknown(objectOf(id)), unknownObject);
    mayHoldAsUnknown(id);
    if (id == Builtins::Thread) {
        unknownCodeStartsThreads = true;
        add(m_mayFindThreadUnseen, unknownObject);
        add(m_threads, unknownObject);
    }
    if (entry.flags.contains(BuiltinFlag::IsGlobalObject) || id == Builtins::ThreadPrototype)
        add(m_leaksWayToThreads, unknownObject);
    if (entry.origin != BuiltinOrigin::Engine || entry.flags.contains(BuiltinFlag::IsLockedObject))
        return;
    if (entry.kind != BuiltinKind::Method)
        add(m_climbsFromUnknown, unknownObject);
    if (entry.kind == BuiltinKind::Prototype || writesAnyProperty(id))
        didWriteToUnknown(Slot::Prototype);
}

// As `return Thread;` does, and "Thread 1 is done" or "runs on a Thread" does not.
static bool readsLikeUseOfThread(StringView text)
{
    constexpr auto name = "Thread"_s;
    auto isOfName = [](char16_t character) { return isASCIIAlphanumeric(character) || character == '_' || character == '$'; };
    for (size_t index = text.find(name); index != notFound; index = text.find(name, index + 1)) {
        size_t before = index;
        while (before && text[before - 1] == ' ')
            --before;
        size_t end = index + name.length();
        size_t after = end;
        while (after < text.length() && text[after] == ' ')
            ++after;
        bool mayBegin = !before || !isOfName(text[before - 1]) || text.left(before).endsWith("return"_s) || text.left(before).endsWith("extends"_s);
        bool mayEnd = after == text.length() ? after == end : StringView(";,.()[]{}?|&'\"\r\n"_s).contains(text[after]);
        if (mayBegin && mayEnd)
            return true;
    }
    return false;
}

void Flow::didSpell(Key key)
{
    if (key == m_keyOfStackTraceHook)
        add(m_hooksStackTraces, unknownObject);
    if (key.kind() != Key::Kind::Text || key.number() < Key::firstName || m_spellsThread)
        return;
    StringView text(byteCast<Latin1Character>(program.string(StringID(key.number() - Key::firstName))));
    m_spellsThread = key == keyOf(BuiltinNames::Thread) || text.contains("new Thread"_s) || (mayRunUnseenCode && readsLikeUseOfThread(text));
}

// Or is the Unknown object itself.
Node Flow::inheritsFromUnknown(Object object)
{
    if (!at(object).isMadeByProgram())
        return isUnknown(object) && !at(object).entry ? m_unknown : Node();
    Node& node = at(object).inheritsFromUnknown;
    if (!node) {
        node = newNode();
        watch(storedIn(object, Slot::Prototype), [this, node](Object prototype) { flow(isUnknown(prototype) ? m_unknown : inheritsFromUnknown(prototype), node); });
    }
    return node;
}

void Flow::whenInheritsFromUnknown(Node receiver, WTF::Function<void()>&& function)
{
    Node found = newNode();
    watch(receiver, [this, found](Object object) { flow(inheritsFromUnknown(object), found); });
    whenFilled(found, WTF::move(function));
}

// For a read whose result the program does more with than call it.
void Flow::willTakeByName(Node receiver, Key key)
{
    Node taken = key.isTextWildcard() ? m_takesAnyNameFromUnknown : willStoreIn(m_takenFromUnknown, key);
    if (objectsOf(taken).empty())
        watch(receiver, [this, taken](Object object) { flow(inheritsFromUnknown(object), taken); });
}

// For a read whose result the program gets.
void Flow::willReadByName(Node receiver, Key key, Node result)
{
    BuiltinName name = builtinNameOf(key);
    auto isAnyOf = [&](std::initializer_list<BuiltinName> names) { return std::ranges::contains(names, name); };
    bool findsHolder = key == Slot::Prototype || isAnyOf({ BuiltinNames::prototype, BuiltinNames::constructor, BuiltinNames::__proto__ });
    bool climbs = findsHolder || key.isTextWildcard() || name == BuiltinNames::getPrototypeOf;
    bool findsWriter = isAnyOf({ BuiltinNames::assign, BuiltinNames::defineProperty, BuiltinNames::defineProperties, BuiltinNames::setPrototypeOf, BuiltinNames::__defineGetter__, BuiltinNames::__defineSetter__, BuiltinNames::Reflect });
    BuiltinID global = name ? builtins.findGlobal(name) : BuiltinID();
    climbs |= global && builtins.at(global).origin == BuiltinOrigin::Engine && builtins.at(global).kind != BuiltinKind::Function;
    if (!climbs && !findsWriter)
        return;
    whenInheritsFromUnknown(receiver, [=, this] {
        if (findsHolder || key.isTextWildcard())
            add(result, findsHolder ? m_aboveUnknown : m_maybeAboveUnknown);
        if (climbs)
            add(m_climbsFromUnknown, unknownObject);
        if (findsWriter)
            didWriteToUnknown(Slot::Prototype);
        if (name == BuiltinNames::Thread)
            add(m_escaped, objectOf(Builtins::Thread));
    });
}

void Flow::didRunUnknownCode(Step step, Object world)
{
    bool isLocal = world == localObject;
    if (std::exchange(isLocal ? at(step).runsLocalCode : at(step).runsUnknownCode, true))
        return;
    at(step).isPlainCall = false;
    if (isLocal)
        raise(m_runsLocalCode);
    else
        callersOfUnknownCode.append(step);
    // Threads run a large package, nearly all of which comes out Shared. Following it finely would only slow the build.
    constexpr unsigned mostCallersOnThreads = 2048;
    if (mayRunUnseenCode && m_limits.coarseCode != CoarseCode::All && sideOf(step) == Side::Thread)
        m_cannotFollow |= ++m_callersOfUnknownCodeOnThreads > mostCallersOnThreads;
    add(at(step).thrown, world);
    addEdge(step, isLocal ? localCode : unknownCode, EdgeKind::Call);
}

void Flow::escape(Step step, Node node, Object world)
{
    watch(node, [=, this](Object object) {
        if (at(object).isPrimitive())
            return;
        didRunUnknownCode(step, world);
        add(sinkOf(step, world), object);
    });
}

void Flow::callUnknown(const Call& call, Object world)
{
    didRunUnknownCode(call.step, world);
    Node sink = sinkOf(call.step, world);
    // A built-in that is the receiver is where the function was found.
    flow(select(call.step, call.thisValue, [](auto& data) { return data.kind != ObjectKind::Builtin; }), sink);
    for (Node argument : call.arguments)
        flow(argument, sink);
    flow(call.rest, sink);
    flow(call.newTarget, world == localObject ? m_locallyExposed : m_escaped);
    mayPassReceiver(call);
    flow(valueOf(world), call.result);
}

void Flow::callUnknownProperty(Object property, Call call)
{
    // A patch that uses its receiver counts as a leak of the host.
    if (property == libraryProperty)
        call.thisValue = select(call.step, call.thisValue, [](auto& data) { return !data.entry; });
    callUnknown(call, worldOf(call.step, property));
}

void Flow::handToListeners(Side side, Node thrown)
{
    if (!mayListenForUncaught)
        return;
    if (!tellsLibraryApart())
        return flow(thrown, m_escaped);
    whenFilled(m_hasListeners, [=, this] {
        watch(thrown, [=, this](Object object) { add(side == Side::Thread || object == localObject || at(object).side == Side::Thread ? m_local : m_escaped, object); });
    });
}

void Flow::reportUncaught(Step step, Node thrown)
{
    handToListeners(sideOf(step), thrown);
    mayPrintLater(step, thrown);
    uncaught.append(step);
    if (mayListenForUncaught && worldOf(step) == localObject)
        whenFilled(m_hasListeners, [=, this] { didRunUnknownCode(step, localObject); });
}

// Properties.

void Flow::access(const AccessData& data)
{
    if (!data.base)
        return;
    accesses.append(data);
    follows(data.base, data.loaded);
    const Set& set = m_sets[at(data.base).set];
    if (set.isConstant && !isUnknown(set.members[0]) && !at(set.members[0]).isError && !at(set.members[0]).mayHaveLazyMembers)
        return;
    watch(data.base, [this, step = data.step, key = data.key, kind = data.kind, isPrinted = at(data.base).isPrinted](Object object) {
        if (isUnknown(object) && !at(object).entry) {
            didRunUnknownCode(step, object);
            if (kind == AccessKind::Reshape) {
                didWriteToUnknown({ });
                raise(m_storesObjectInUnknown);
            }
        } else if (at(object).entry) {
            // It may be something that a function of the program has given to the library.
            if (kind != AccessKind::Hold && confinementOf(at(object).entry) == Confinement::KeepsForAll && at(object).part == PartOfEntry::Other)
                didRunUnknownCode(step, worldOf(step));
        } else if (at(object).mayHaveLazyMembers) {
            if (kind == AccessKind::Reshape || (kind != AccessKind::Hold && (!key || key.isTextWildcard())))
                didRunLibrary(step);
        } else if (at(object).isError && kind != AccessKind::Hold && (!key || key.isProperty())) {
            // It gets its stack when it is first asked about its properties.
            whenFilled(m_hooksStackTraces, [this, step] { didRunUnknownCode(step); });
            auto isAddedLate = [&] {
                return key.isTextWildcard() || std::ranges::any_of(std::array { "stack"_s, "line"_s, "column"_s, "sourceURL"_s, "originalLine"_s, "originalColumn"_s }, [&](ASCIILiteral name) { return key == keyNamed(name); });
            };
            // Unknown code may have set a hook under a name that the program does not spell.
            if (!m_limits.assumesNothingAdded && !isPrinted && (!key || isAddedLate()))
                escape(step, nodeOf(object));
            if (sideOf(step) == Side::Thread && nodeOf(object) == errorOfEngine(step) && (kind != AccessKind::Read || isAddedLate()))
                add(m_threadsChangeErrorsOfEngine, unknownObject);
        }
    });
}

void Flow::lookUp(Step step, Node receiver, Key key, Depth depth, Node loaded, Handler&& function)
{
    watch(receiver, [=, this, handler = addHandler(WTF::move(function))](Object object) {
        if (at(object).entry)
            return subscribe(memberOfLibrary(object, key), handler, object);
        // The library keeps objects for all threads in its prototypes, and under its own symbols.
        if (loaded && depth == Depth::Chain && tellsLibraryApart() && (object == m_aboveUnknown ? key.isProperty() && key != keyOf(BuiltinNames::name) : isUnknown(object) && key == Key::anySymbol()))
            add(loaded, m_maybeAboveUnknown);
        if (key.isWildcard() && depth == Depth::Chain && isCoarse(step)) {
            add(m_climbsFromUnknown, unknownObject);
            escape(step, nodeOf(object));
            return subscribe(nodeOf(unknownProperty), handler, object);
        }
        Node found = foundIn(object, key, depth);
        follows(found, loaded);
        subscribe(found, handler, object);
        if (at(object).kind >= ObjectKind::Variable)
            subscribe(changesByUnknownCode(object, sideOf(step)), handler, object);
    });
}

// Runs the function once for each thing that a lookup finds, with just the receivers that it is found for.
Flow::Handler Flow::groupReceivers(Step step, Node receiver, WTF::Function<void(Object, Node)>&& function)
{
    return [this, step, receiver, function = WTF::move(function), groups = MapOfWords<Node>()](Object found, Object object) mutable {
        Node group = groups.get(found.index());
        if (!group) {
            group = newNode(step);
            at(group).isNeverNullish = true;
            follows(receiver, group);
            groups.add(found.index(), group);
            function(found, group);
        }
        add(group, object);
    };
}

Node Flow::load(Step step, Node base, Key key, AccessKind kind)
{
    Node result = newNode(step);
    access({ step, base, key, kind, false, result, { } });
    if (kind == AccessKind::Hold) {
        watch(base, [=, this](Object object) { flow(isUnknown(object) ? nodeOf(object) : storedIn(object, key), result); });
        return result;
    }
    lookUp(step, base, key, Depth::Own, result, [=, this](Object found, Object object) {
        if (isUnknownProperty(found)) {
            Object world = worldOf(step, found);
            add(result, world);
            didReadUnknown(world, key);
            if (at(object).entry && found == unknownProperty)
                add(m_escaped, object);
        } else if (!at(found).isAccessor())
            add(result, found);
    });
    return result;
}

void Flow::store(Step step, Node base, Key key, Node value, AccessKind kind, bool isToOtherReceiver)
{
    didSpell(key);
    access({ step, base, key, kind, false, { }, value, isToOtherReceiver });
    // A lookup in its heir can make the stack of an error.
    if (key == Slot::Prototype)
        escape(step, select(step, value, [](auto& data) { return data.isError; }));
    // An object gets a new structure when it first becomes a prototype. Classifier::effectOf() says for which that is a write.
    if (key == Slot::Prototype)
        access({ step, select(step, value, [this](auto& data) { return data.isMadeByProgram() ? !data.layoutOfInstances : data.kind == ObjectKind::Unknown || (data.kind == ObjectKind::Builtin && builtins.at(data.builtin).kind != BuiltinKind::Prototype); }), key, AccessKind::Read, false, { }, { }, false, true });
    watch(base, [=, this](Object object) {
        const ObjectData& data = at(object);
        if (data.isPrimitive() || object == m_aboveUnknown || object == m_maybeAboveUnknown || (data.kind == ObjectKind::Builtin && isConstantMember(object, key)))
            return;
        if (data.entry)
            return storeInLibrary(step, object, key, value);
        if (isUnknown(object)) {
            flow(value, object == localObject ? m_local : m_escaped);
            if (tellsLibraryApart())
                whenFilled(select({ }, value, [](auto& data) { return !data.isPrimitive(); }), [=, this] { didStoreObjectInUnknown(object, key); });
            return didWriteToUnknown(key);
        }
        bool isNumeric = data.isView ? key == Key::element() : data.is(BuiltinClasses::Array) && key == keyOf(BuiltinNames::length);
        if (isNumeric || (key.isTextWildcard() && (data.isView || data.is(BuiltinClasses::Array))))
            convert(step, value);
        if (isNumeric)
            return;
        flow(value, willStoreIn(object, key));
        if (key == keyOf(BuiltinNames::constructor) && !(kind == AccessKind::Hold && data.layoutOfInstances))
            add(givenConstructorOf(object), stringObject);
        if (kind != AccessKind::Hold && (key == Key::anyText() || key == keyOf(BuiltinNames::constructor)))
            mayLoseConstructor(object);
        if (kind == AccessKind::Hold) {
            places[placeOf(object, key)].isThereFromBirth = true;
            return;
        }
        // The host may have other ways to its objects, and it may read what is added to them.
        if (data.isOfHost && data.isMadeByProgram() && key != Slot::Target) {
            BuiltinName name = builtinNameOf(key);
            BuiltinID member = name ? builtins.findForInstance(data.builtinClass, name).member : BuiltinID();
            if (kind == AccessKind::Reshape || !member || builtins.at(member).kind != BuiltinKind::Accessor)
                escape(step, nodeOf(object), worldOf(step, builtins.at(data.builtinClass).prototype));
        }
        // set() takes its value to go to the accessor.
        if (data.is(BuiltinClasses::ThreadLocal) && (key == Slot::Prototype || key.isTextWildcard() || key == keyOf(BuiltinNames::value)))
            escape(step, nodeOf(object));
        bool isSeenByListeners = mayListenForUncaught && data.is(BuiltinClasses::Promise) && key.kind() != Key::Kind::Slot;
        // The models of their methods take these to have no functions of their own.
        if (isSeenByListeners || ((data.is(BuiltinClasses::RegExp) || data.is(BuiltinClasses::Promise)) && (key.isWildcard() || key == Slot::Prototype || builtinNameOf(key)))) {
            watch(value, [this, step, object](Object stored) {
                if (!at(stored).isPrimitive())
                    escape(step, nodeOf(object), worldOf(step));
            });
        }
    });
}

Node Flow::get(Step step, Node base, Key key, Depth depth, Node receiver)
{
    Node result = newNode(step);
    access({ step, base, key, AccessKind::Read, depth > Depth::Own, result, { } });
    lookUp(step, base, key, depth, result, [=, this, callGetter = Handler()](Object found, Object object) mutable {
        if (at(found).isOfHost && (at(object).kind == ObjectKind::Builtin || at(found).kind == ObjectKind::Builtin) && isMadeByLibrary(at(found).builtin))
            didRunLibrary(step, at(found).builtin);
        if (!at(found).isAccessor())
            return add(result, found);
        if (at(found).kind == ObjectKind::Setter)
            return;
        if (!callGetter) {
            callGetter = groupReceivers(step, base, [=, this](Object getter, Node group) {
                Call call { step, receiver ? receiver : group, { }, { }, { }, result };
                if (isUnknownProperty(getter)) {
                    didReadUnknown(worldOf(step, getter), key);
                    callUnknownProperty(getter, call);
                } else
                    callModel(getter, BuiltinCallMode::Get, call);
            });
        }
        callGetter(found, object);
    });
    return result;
}

Node Flow::getByValue(Step step, Node base, Node keys, Node receiver)
{
    Node result = newNode(step);
    forEachKey(step, keys, [=, this](Key key) {
        willReadByName(base, key, result);
        willTakeByName(base, key);
        flow(get(step, base, key, Depth::Chain, receiver), result);
    });
    return result;
}

void Flow::set(Step step, Node base, Key key, Node value, Node receiver)
{
    if (!receiver && key == keyOf(BuiltinNames::value))
        store(step, select(step, base, [](auto& data) { return !data.is(BuiltinClasses::ThreadLocal); }), key, value);
    else
        store(step, receiver ? receiver : base, key, value, AccessKind::Write, !!receiver);
    if (receiver)
        whenFilled(select(step, receiver, [](auto& data) { return data.mayHaveLazyMembers; }), [=, this] { didRunLibrary(step); });
    access({ step, base, key, AccessKind::Read, true, { }, { } });
    lookUp(step, base, key, Depth::Chain, { }, [=, this, callSetter = Handler()](Object found, Object object) mutable {
        if (!at(found).isAccessor() || at(found).kind == ObjectKind::Getter || (at(object).entry && found == libraryProperty))
            return;
        if (!callSetter) {
            callSetter = groupReceivers(step, base, [=, this](Object setter, Node group) {
                Call call = newCall(step, receiver ? receiver : group, { value });
                if (isUnknownProperty(setter))
                    callUnknownProperty(setter, call);
                else
                    callModel(setter, BuiltinCallMode::Set, call);
            });
        }
        callSetter(found, object);
    });
}

// A proxy among the prototypes is asked, but it is not handed the receiver.
void Flow::has(Step step, Node base, Key key)
{
    access({ step, base, key, AccessKind::Read, true, { }, { } });
    lookUp(step, base, Key::element(), Depth::Chain, { }, [this, step](Object found, Object) {
        if (isUnknownProperty(found))
            didRunUnknownCode(step, worldOf(step, found));
    });
}

void Flow::defineAccessor(Step step, Node base, Key key, ObjectKind kind, Node function)
{
    whenFilled(function, [=, this] {
        Node accessor = born(step, allocate(step, kind));
        initialize(step, accessor, Slot::Target, function);
        store(step, base, key, accessor, AccessKind::Reshape);
    });
}

void Flow::forEachKey(Step step, Node keys, WTF::Function<void(Key)>&& function)
{
    if (keys && at(keys).literal)
        return function(at(keys).literal);
    function(Key::element());
    watch(convert(step, keys), [function = WTF::move(function)](Object primitive) {
        if (isString(primitive))
            function(primitive == stringObject ? Key::anyText() : Key::anyOrdinaryText());
        else if (primitive == symbolObject)
            function(Key::anySymbol());
    });
}

void Flow::forEachOwnKey(Step step, Node source, WTF::Function<void(Key)>&& function)
{
    touch(step, source, AccessKind::Read);
    willTakeEveryProperty(source);
    uint32_t handler = addHandler([this, function = WTF::move(function), seen = SetOfWords()](Object member, Object context) mutable {
        auto visit = [&](Key key) {
            if (key.isProperty() && seen.add(key.bits()).isNewEntry)
                function(key);
        };
        if (context != unknownObject)
            return visit(places[member.index()].key);
        visit(Key::anyText());
        visit(Key::anySymbol());
    });
    watch(source, [=, this](Object object) {
        if (isUnknown(object) || at(object).hasMembersOfHost() || at(object).enumeratesMembersOfEngine)
            return subscribe(m_unknown, handler, unknownObject);
        subscribe(storedKeysOf(object), handler, object);
        subscribe(changesByUnknownCode(object, sideOf(step)), handler, unknownObject);
        if (at(object).kind == ObjectKind::Builtin || at(object).kind == ObjectKind::Closure || at(object).kind == ObjectKind::Plain) {
            Node isWritten = join({ }, { passesForUnknown(object), at(object).kind == ObjectKind::Builtin ? m_unknown : Node() });
            whenFilled(storedKeysOf(m_writesToUnknown), [this, isWritten] { add(isWritten, unknownObject); });
            whenFilled(isWritten, [=, this] {
                for (Key key : { Key::anyText(), Key::anySymbol() })
                    subscribe(select(step, foundIn(object, key, Depth::Own), [](auto& data) { return data.kind == ObjectKind::UnknownProperty; }), handler, unknownObject);
            });
        }
    });
}

void Flow::copyProperties(Step step, Node target, Node source, bool assigns)
{
    touch(step, target, AccessKind::Reshape);
    forEachOwnKey(step, source, [=, this](Key key) {
        Node value = get(step, source, key, Depth::Own);
        if (assigns)
            set(step, target, key, value);
        else
            store(step, target, key, value);
    });
}

// The primitives that ToPrimitive may give.
Node Flow::convert(Step step, Node value)
{
    if (!value)
        return { };
    const Set& set = m_sets[at(value).set];
    if (set.isConstant && at(set.members[0]).isPrimitive())
        return value;
    Node result = newNode();
    watch(value, [=, this, input = Node()](Object object) mutable {
        if (at(object).isPrimitive())
            return add(result, object);
        if (isUnknown(object)) {
            didRunUnknownCode(step, worldOf(step, object));
            return flow(m_primitives, result);
        }
        if (!input) {
            auto conversion = m_conversions.get(step.index());
            if (!conversion.first) {
                conversion = { newNode(step), newNode() };
                m_conversions.add(step.index(), conversion);
                Node answers = join(step, { invoke(step, conversion.first, BuiltinNames::toPrimitiveSymbol, { m_string }), invoke(step, conversion.first, BuiltinNames::valueOf), invoke(step, conversion.first, BuiltinNames::toString) });
                watch(answers, [this, output = conversion.second](Object answer) {
                    if (isUnknown(answer))
                        flow(m_primitives, output);
                    else if (at(answer).isPrimitive())
                        add(output, answer);
                });
            }
            input = conversion.first;
            follows(value, input);
            flow(conversion.second, result);
        }
        add(input, object);
    });
    return result;
}

// No name on Object.prototype has the text of a number, a boolean, undefined or null in it.
Node Flow::concatenate(Step step, std::span<const Node> parts, Node otherwise)
{
    auto mayBePartOfName = [&](Key literal) {
        if (literal.kind() != Key::Kind::Text || literal == Key::element())
            return !literal;
        auto text = program.string(StringID(literal.number() - Key::firstName));
        return text.empty() || std::ranges::any_of(builtins.memberEntriesOf(Builtins::ObjectPrototype), [&](const Builtin& member) { return WTF::contains(builtins.textOf(member.name), text); });
    };
    Node result = join({ }, { otherwise });
    at(result).isNeverNullish = true;
    bool mayBeName = std::ranges::all_of(parts, [&](Node part) { return part && mayBePartOfName(at(part).literal); });
    uint32_t handler = addHandler([this, result, mayBeName, partsLeft = parts.size(), seen = BitVector()](Object primitive, Object index) mutable {
        if (!isString(primitive) || seen.set(index.index()))
            return;
        add(result, ordinaryStringObject);
        if (!--partsLeft && mayBeName)
            add(result, stringObject);
    });
    for (size_t index = 0; index < parts.size(); ++index) {
        if (parts[index])
            subscribe(convert(step, parts[index]), handler, Object(index));
    }
    return result;
}

// Its enumerable names.
Node Flow::enumerate(Step step, Node object, bool inherits)
{
    Node names = join({ }, { m_ordinaryString });
    Node holders = newUnboundedNode();
    flow(object, holders);
    watch(holders, [=, this](Object holder) {
        if (isUnknown(holder) || isUnknownProperty(holder) || at(holder).isOfHost)
            return add(names, stringObject);
        if (inherits)
            flow(storedIn(holder, Slot::Prototype), holders);
        flow(changesByUnknownCode(holder, sideOf(step)), holders);
        flow(givenConstructorOf(holder), names);
        watch(foundIn(holder, Key::anyText(), Depth::OwnWithoutBuiltinMembers), [this, names](Object found) {
            if (found == unknownProperty)
                add(names, stringObject);
        });
        watch(storedKeysOf(holder), [this, names](Object place) {
            if (Key key = places[place.index()].key; key != keyOf(BuiltinNames::constructor))
                flow(stringOf(key), names);
        });
    });
    return names;
}

Node Flow::toObject(Step step, Node value)
{
    Node result = join(step, { value });
    at(result).isNeverNullish = true;
    watch(value, [=, this](Object object) {
        if (!at(object).isPrimitive())
            return;
        constexpr uint32_t tag = 102;
        Object wrapper = allocate(step, ObjectKind::Plain, { }, tag);
        at(wrapper).isWrapper = true;
        flow(storedIn(object, Slot::Prototype), willStoreIn(wrapper, Slot::Prototype));
        if (isString(object))
            add(willStoreIn(wrapper, Key::element()), ordinaryStringObject);
        add(result, wrapper);
    });
    return result;
}

Node Flow::elementsOf(Step step, Node list)
{
    convert(step, get(step, list, BuiltinNames::length));
    return get(step, list, Key::element());
}

Node Flow::drain(Step step, Node iterator)
{
    Node result = invoke(step, iterator, BuiltinNames::next);
    invoke(step, iterator, BuiltinNames::returnKeyword);
    get(step, result, BuiltinNames::done);
    return get(step, result, BuiltinNames::value);
}

// Calls.

bool Flow::isOfLibrary(FunctionID id) const
{
    const Function& function = program.at(id);
    return function.role != FunctionRole::Source || program.at(function.module).flags.contains(ModuleFlags::IsLibrary);
}

bool Flow::isCoarse(FunctionID id, Side side) const
{
    switch (m_limits.coarseCode) {
    case CoarseCode::None:
        return false;
    case CoarseCode::FarFromThreads:
        return side == Side::Main && !m_modulesThatNameThread.get(program.at(id).module.index());
    case CoarseCode::All:
        return true;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

Activation Flow::newActivation(FunctionID id, Side side, Step creator)
{
    Activation activation(activations.size());
    activations.append(ActivationData { });
    ActivationData& data = at(activation);
    data.function = id;
    data.side = side;
    data.creator = creator;
    data.isCoarse = id ? isCoarse(id, side) : creator && isCoarse(creator) && side == sideOf(creator);
    data.thrown = newNode({ }, data.isCoarse);
    at(data.thrown).isStale = true;
    flow(m_errorsOfEngine[static_cast<size_t>(side)], data.thrown);
    if (!id)
        return activation;
    const Function& function = program.at(id);
    data.callee = newUnboundedNode();
    data.result = newNode({ }, data.isCoarse);
    if (function.hasAny({ FunctionFlags::HasRestParameter, FunctionFlags::HasHiddenRest }))
        data.rest = newNode({ }, data.isCoarse);
    for (unsigned i = function.numberOfEntryParameters(); i--;)
        data.values.append(newNode({ }, data.isCoarse));
    if (facts.bodies().has(id) && facts.mayBeReached(id))
        m_bodiesToFollow.append(activation);
    return activation;
}

// While the limits last, each path of calls has its own.
Activation Flow::activationFor(FunctionID id, Step step)
{
    uint64_t word = wordOf(id.index(), step.index());
    if (Activation known = m_activationsByStep.get(word))
        return known;
    Side side = sideOf(step);
    auto find = [&] {
        uint64_t common = wordOf(id.index(), static_cast<uint32_t>(side));
        const BodyIndex* body = facts.bodies().find(id);
        constexpr uint64_t mostCopiedValues = 100'000;
        if (body && m_limits.copiesFunctions && m_copiedValues < mostCopiedValues && !isCoarse(id, side)) {
            constexpr unsigned mostCopies = 24;
            constexpr unsigned deepestCopy = 16;
            unsigned depth = 0;
            for (Step above = step; above && sideOf(above) == side && depth < deepestCopy; above = at(at(above).activation).creator, ++depth) {
                if (at(at(above).activation).function == id)
                    return at(above).activation;
            }
            unsigned& copies = m_numberOfCopies.add(common, 0).iterator->value;
            if (depth < deepestCopy && copies < mostCopies) {
                if (copies++)
                    m_copiedValues += body->numberOfValues();
                return newActivation(id, side, step);
            }
        }
        return m_commonActivations.ensure(common, [&] { return newActivation(id, side, step); }).iterator->value;
    };
    Activation activation = find();
    m_activationsByStep.add(word, activation);
    addEdge(step, activation, EdgeKind::Call);
    flow(at(activation).thrown, at(step).thrown);
    return activation;
}

Step Flow::newStep(Activation activation, BlockID block, uint32_t position, Node thrown)
{
    StepData data;
    data.activation = activation;
    data.block = block;
    data.position = position;
    data.thrown = thrown;
    steps.append(data);
    at(activation).steps.append(Step(steps.size() - 1));
    return at(activation).steps.last();
}

// Stands for all that the step leaves to be done later. What the step has goes there through keepFor().
Step Flow::jobOf(Step step, EdgeKind kind)
{
    uint64_t word = wordOf(step.index(), static_cast<uint32_t>(kind));
    if (Step known = m_jobs.get(word))
        return known;
    Step job = step;
    constexpr unsigned deepestJob = 3;
    unsigned depth = 0;
    for (Step above = step; above && !at(at(above).activation).function; above = at(at(above).activation).creator)
        ++depth;
    if (depth < deepestJob) {
        Activation activation = newActivation({ }, kind == EdgeKind::Spawn ? Side::Thread : sideOf(step), step);
        job = newStep(activation, { }, 0, at(activation).thrown);
    }
    m_jobs.add(word, job);
    edges.append({ step, at(job).activation, kind });
    return job;
}

Node Flow::frameOf(Activation activation)
{
    if (!at(activation).frame) {
        Object frame = newObject(ObjectKind::Frame, activation);
        at(frame).coroutine = activation;
        at(activation).frame = nodeOf(frame);
    }
    return at(activation).frame;
}

Node Flow::keepFor(Step job, Node node)
{
    flow(node, willStoreIn(objectsOf(frameOf(at(job).activation))[0], Slot::Value));
    return stale(node);
}

void Flow::addEdge(Step step, Activation activation, EdgeKind kind)
{
    if (m_edges.add(wordOf(step.index(), activation.index())).isNewEntry)
        edges.append({ step, activation, kind });
}

Call Flow::newCall(Step step, Node thisValue, std::initializer_list<Node> arguments, Node rest)
{
    return { step, thisValue, arguments, rest, { }, newNode(step) };
}

Node Flow::call(Node callee, const Call& call)
{
    watch(callee, [this, callee, call](Object object) { callObject(object, callee, call); });
    return call.result;
}

void Flow::callObject(Object callee, Node calleeNode, const Call& given)
{
    const ObjectData& data = at(callee);
    if (!isUnknown(callee) && !data.isFunction() && data.kind != ObjectKind::Builtin)
        return;
    Call call = given;
    if (call.newTarget == calleeNode)
        call.newTarget = nodeOf(callee);
    mainCallsLocalCode |= callee == localObject && sideOf(call.step) == Side::Main;
    if (isUnknown(callee)) {
        watch(call.thisValue, [this](Object receiver) {
            if (at(receiver).kind != ObjectKind::Builtin)
                return;
            if (receiver == m_accessorsOfProto)
                add(m_escaped, receiver);
            add(passesForUnknown(receiver), unknownObject);
            mayHoldAsUnknown(at(receiver).builtin);
        });
    }
    if (isUnknown(callee) && !data.entry) {
        didBorrowMethodFor(call.thisValue);
        callUnknown(call, callee);
    } else if (data.kind == ObjectKind::Closure)
        callClosure(callee, calleeNode, call);
    else
        callModel(callee, call.newTarget ? BuiltinCallMode::Construct : BuiltinCallMode::Call, call);
}

void Flow::callClosure(Object closure, Node calleeNode, const Call& call)
{
    const Function& function = program.at(at(closure).function);
    bool isByUnknownCode = call.step == unknownStep || call.step == localStep;
    if (call.newTarget ? function.constructorForm() == ConstructorForm::NotConstructor : isClassConstructorOf(function.kind) && !isByUnknownCode)
        return;
    ActivationData& callee = at(activationFor(at(closure).function, call.step));
    add(callee.callee, closure);
    follows(calleeNode, callee.callee);

    Node thisValue = call.thisValue;
    if (call.newTarget && !isClassConstructorOf(function.kind)) {
        Object object = allocate(call.step, ObjectKind::Plain, Builtins::ObjectPrototype);
        at(object).isConstructed = true;
        thisValue = born(call.step, object);
        initialize(call.step, thisValue, Slot::Prototype, get(call.step, call.newTarget, BuiltinNames::prototype));
        Node afterwards = alias(thisValue, call.step);
        at(afterwards).outlastsStep = true;
        flow(afterwards, call.result);
    }
    if (auto index = function.thisParameterIndex()) {
        flow(thisValue, callee.values[*index]);
        if (function.has(FunctionFlags::IsSloppy) && call.step != unknownStep && !(thisValue && at(thisValue).isNeverNullish))
            add(callee.values[*index], objectOf(Builtins::GlobalThis));
        if (function.has(FunctionFlags::IsSloppy) && call.step == unknownStep)
            raise(m_mayHoldGlobalObject);
    }
    if (auto index = function.newTargetParameterIndex())
        flow(isByUnknownCode ? join({ }, { valueOf(worldOf(call.step)), nodeOf(closure) }) : call.newTarget, callee.values[*index]);
    unsigned count = function.numberOfPositionalParameters();
    for (unsigned i = 0; i < count; ++i)
        flow(call.argument(i), callee.values[function.firstParameterIndex() + i]);
    if (callee.rest)
        flow(argumentsFrom(call, count), callee.rest);
    flow(callee.result, call.result);
}

// Of anything callable that has no body to follow.
void Flow::callModel(Object callee, BuiltinCallMode mode, const Call& given)
{
    Step step = given.step;
    at(step).isPlainCall = false;
    Call call = given;
    if (!call.isOfOperation) {
        // Models can call each other in circles, so the calls that they make of one callee in one step are merged.
        constexpr size_t mostArguments = 6;
        if (call.arguments.size() > mostArguments) {
            call.rest = argumentsFrom(call, mostArguments);
            call.arguments.shrink(mostArguments);
        }
        auto isNeverNullish = [&](Node node) { return node && at(node).isNeverNullish; };
        auto& known = m_nestedCalls.add(wordOf(step.index(), callee.index() << 2 | static_cast<uint32_t>(mode)), Vector<Call, 1>()).iterator->value;
        size_t index = known.findIf([&](const Call& other) {
            return other.arguments.size() == call.arguments.size() && !other.rest == !call.rest && isNeverNullish(other.thisValue) == isNeverNullish(call.thisValue);
        });
        bool isNew = index == notFound;
        if (isNew) {
            index = known.size();
            known.append({ step, newNode(step), { }, call.rest ? newNode(step) : Node(), call.newTarget ? newNode(step) : Node(), newNode(step) });
            at(known[index].thisValue).isNeverNullish = isNeverNullish(call.thisValue);
            for (size_t i = call.arguments.size(); i--;)
                known[index].arguments.append(newNode(step));
        }
        const Call& merged = known[index];
        flow(call.thisValue, merged.thisValue);
        for (size_t i = 0; i < call.arguments.size(); ++i)
            flow(call.arguments[i], merged.arguments[i]);
        flow(call.rest, merged.rest);
        flow(call.newTarget, merged.newTarget);
        flow(merged.result, call.result);
        if (!isNew)
            return;
        call = merged;
    }
    call.isOfOperation = false;

    const ObjectData& data = at(callee);
    if (data.entry)
        return callLibrary(callee, call);
    if (callee == m_accessorsOfProto) {
        callBuiltin(data.builtin, BuiltinCallMode::Get, call);
        mode = BuiltinCallMode::Set;
    }
    if (data.builtin)
        return callBuiltin(data.builtin, mode, call);
    Node target = load(step, nodeOf(callee), Slot::Target, AccessKind::Hold);
    if (data.kind == ObjectKind::ResolveFunction)
        return resolve(step, target, call.argument(0));
    if (data.kind == ObjectKind::RejectFunction)
        return reject(step, target, call.argument(0));
    if (data.kind == ObjectKind::BoundFunction) {
        call.thisValue = load(step, nodeOf(callee), Slot::This, AccessKind::Hold);
        if (call.newTarget)
            call.newTarget = join(step, { call.newTarget, target });
        Node bound = load(step, nodeOf(callee), Slot::Arguments, AccessKind::Hold);
        whenFilled(bound, [=, this] {
            this->call(target, { step, call.thisValue, { }, join(step, { bound, argumentsFrom(call, 0) }), call.newTarget, call.result });
        });
    }
    this->call(target, call);
}

// The callee was read from call.thisValue under the key.
// The receiver may be a prototype, or another object of the library that all threads have, and the method may keep something in it.
void Flow::willCallMethodOfCommonObject(Object receiver, Key key)
{
    const ObjectData& data = at(receiver);
    BuiltinName name = builtinNameOf(key);
    auto isMemberOf = [&](BuiltinID holder) { return name && name != BuiltinNames::constructor && builtins.findOwnMember(holder, name); };
    if (std::ranges::any_of(std::initializer_list<BuiltinID> { Builtins::FunctionPrototype, Builtins::NumberPrototype, Builtins::ObjectPrototype, Builtins::StringPrototype }, isMemberOf))
        return;
    if (data.entry) {
        // Without `new`, a constructor fills the module or the class that it was found on.
        auto text = key.kind() == Key::Kind::Text && key.number() >= Key::firstName ? program.string(StringID(key.number() - Key::firstName)) : std::span<const uint8_t>();
        bool mayConstruct = (!text.empty() && isASCIIUpper(text[0])) || key == keyNamed("init"_s) || key == keyNamed("super_"_s);
        if (mayConstruct || (data.part == PartOfEntry::Other && confinementOf(data.entry) != Confinement::KeepsForAll))
            raise(m_patchesModules);
        return;
    }
    if (!isMemberOf(Builtins::ArrayPrototype))
        add(m_escaped, m_maybeAboveUnknown);
    else if (std::ranges::contains(std::initializer_list<BuiltinName> { BuiltinNames::fill, BuiltinNames::push, BuiltinNames::splice, BuiltinNames::unshift }, name)) {
        didWriteToUnknown(Key::element());
        didWriteToUnknown(keyOf(BuiltinNames::length));
        raise(m_storesObjectInUnknown);
    }
}

void Flow::callMethod(Node callee, Key key, const Call& call)
{
    watch(call.thisValue, [this, key](Object receiver) {
        if (receiver == m_aboveUnknown || receiver == m_maybeAboveUnknown || at(receiver).entry)
            willCallMethodOfCommonObject(receiver, key);
    });
    // The lookup below still finds a closure that a full set hides, but `callee` then has no age for it.
    watch(callee, [this, step = call.step](Object object) {
        if (object == unknownObject)
            didRunUnknownCode(step);
    });
    Handler callFound = groupReceivers(call.step, call.thisValue, [this, callee, key, call](Object found, Node group) {
        Call narrowed = call;
        narrowed.thisValue = at(found).entry ? select(call.step, group, [](auto& data) { return !data.entry || data.part == PartOfEntry::Prototype; }) : group;
        if ((isUnknownProperty(found) || at(found).entry) && std::ranges::contains(std::initializer_list<BuiltinName> { BuiltinNames::apply, BuiltinNames::bind, BuiltinNames::call }, builtinNameOf(key)))
            didBorrowMethodFor(call.argument(0));
        mainCallsLocalCode |= found == localProperty && sideOf(call.step) == Side::Main;
        if (isUnknownProperty(found))
            callUnknownProperty(found, narrowed);
        else if (at(found).isAccessor())
            this->call(callee, narrowed);
        else
            callObject(found, callee, narrowed);
    });
    lookUp(call.step, call.thisValue, key, Depth::Chain, { }, [this, callFound = WTF::move(callFound)](Object found, Object receiver) {
        const ObjectData& data = at(found);
        if (found == unknownProperty && at(receiver).kind == ObjectKind::Builtin)
            mayHoldAsUnknown(at(receiver).builtin);
        if (!data.isPrimitive() && data.kind != ObjectKind::Plain && data.kind != ObjectKind::Instance)
            callFound(found, receiver);
    });
}

Node Flow::invoke(Step step, Node receiver, BuiltinName name, std::initializer_list<Node> arguments)
{
    Call call = newCall(step, receiver, arguments);
    callMethod(get(step, receiver, name), keyOf(name), call);
    return call.result;
}

Node Flow::resume(Step step, Node generator, Node sent)
{
    store(step, generator, Slot::Sent, sent);
    watch(generator, [this, step](Object object) {
        if (at(object).coroutine)
            addEdge(step, at(object).coroutine, EdgeKind::Call);
    });
    flow(load(step, generator, Slot::Reason), at(step).thrown);
    return load(step, generator, Slot::Value);
}

// The promises among the values. The rest goes to `others`. A thenable of any other kind is left to unknown code.
Node Flow::thenablesIn(Step step, Node value, Node others)
{
    Node promises = newNode(step);
    Node candidates = newNode(step);
    for (Node node : { promises, candidates, others })
        follows(value, node);
    watch(value, [=, this](Object object) {
        add(at(object).is(BuiltinClasses::Promise) || (isUnknown(object) && !at(object).entry) ? promises : others, object);
        if (!at(object).isPrimitive())
            add(candidates, object);
    });
    whenFilled(candidates, [=, this] {
        Key key = keyOf(BuiltinNames::then);
        access({ step, candidates, key, AccessKind::Read, true, { }, { } });
        lookUp(step, candidates, key, Depth::Chain, { }, [=, this](Object found, Object object) {
            const ObjectData& data = at(found);
            if (data.isPrimitive() || data.kind == ObjectKind::Plain || data.kind == ObjectKind::Instance || data.builtin == Builtins::PromisePrototypeThen)
                return;
            if (data.entry && at(object).entry && confinementOf(data.entry) == Confinement::Stays)
                return;
            Object world = worldOf(step, found);
            add(sinkOf(step, world), object);
            add(promises, world);
        });
    });
    return promises;
}

// Unlike an await, this asks each value for `then` again. What that leads to is added to `promises`.
Node Flow::adoptValuesOf(Step job, Node promises)
{
    Node values = load(job, promises, Slot::Value);
    flow(thenablesIn(job, values, newNode(job)), promises);
    return values;
}

void Flow::react(Step step, Node promise, Step job)
{
    touch(step, promise, AccessKind::Write);
    reactions.append({ step, promise, at(job).activation });
}

Node Flow::await(Step step, Node value)
{
    at(step).suspends = true;
    Node result = newNode(step);
    Node promises = thenablesIn(step, keepFor(step, value), result);
    react(step, promises, step);
    flow(load(step, promises, Slot::Value), result);
    flow(load(step, promises, Slot::Reason), at(step).thrown);
    return result;
}

void Flow::resolve(Step step, Node promise, Node value)
{
    Node others = newNode(step);
    Node promises = thenablesIn(step, value, others);
    store(step, promise, Slot::Value, others);
    whenFilled(promises, [=, this] {
        Step job = jobOf(step);
        react(step, promises, job);
        Node adopted = keepFor(job, promises);
        Node target = keepFor(job, promise);
        store(job, target, Slot::Value, adoptValuesOf(job, adopted));
        reject(job, target, load(job, adopted, Slot::Reason));
    });
}

void Flow::reject(Step step, Node promise, Node reason)
{
    store(step, promise, Slot::Reason, reason);
    reportUncaught(step, reason);
    handToListeners(sideOf(step), promise);
    if (!tellsLibraryApart() || !mayListenForUncaught)
        return;
    // It is reported on the thread that made the promise.
    whenBothFilled(m_hasListeners, select({ }, promise, [side = sideOf(step)](auto& data) { return data.isMadeByProgram() && data.side != side; }), [this] {
        raise(m_hooksLibrary);
        threadsMayMeetInLocalCode = true;
    });
}

// The host prints an error that nothing handles, while the other threads go on. If there may be a listener, it has escaped instead.

void Flow::mayPrintLater(Step step, Node values)
{
    if (!followsPrinting())
        return;
    watch(values, [this, step](Object object) {
        if (isUnknown(object) || (at(object).isMadeByProgram() && !at(object).isAccessor()))
            addEdge(step, at(printerOf(object, step)).activation, EdgeKind::Later);
        else if (at(object).mayHaveLazyMembers)
            didRunLibrary(step);
        mayPrintWhatIsAddedTo(step, object);
    });
}

void Flow::mayPrintWhatIsAddedTo(Step step, Object builtin)
{
    if (at(builtin).kind != ObjectKind::Builtin)
        return;
    for (Key key : { Key::anyText(), Key::anySymbol() })
        whenFilled(select({ }, foundIn(builtin, key, Depth::WithoutBuiltinMembers), [](auto& data) { return !data.isPrimitive(); }), [=, this] { mayPrintLater(step, m_unknown); });
}

// Each object has a job of its own, so that a thread is taken to read only what its own errors lead to.
Step Flow::printerOf(Object object, Step creator)
{
    if (Step known = m_printers.get(object.index()))
        return known;
    const ObjectData& data = at(object);
    Step step = newStep(newActivation({ }, isUnknown(object) && object != unknownObject ? Side::Thread : data.side, creator), { }, 0, newUnboundedNode());
    m_printers.add(object.index(), step);
    if (isUnknown(object)) {
        if (object == unknownObject)
            callersOfUnknownCode.append(step);
        else
            didRunUnknownCode(step, localObject);
        return step;
    }

    Node shown = at(step).thrown;
    mayPrintLater(step, shown);
    watch(changesByUnknownCode(object, data.side), [=, this](Object property) { add(shown, worldOf(step, property)); });
    Node printed = born(step, object);
    at(printed).isPrinted = true;
    access({ step, printed, { }, AccessKind::Read, true, { }, { } });
    watch(storedKeysOf(object), [=, this](Object index) {
        const Place& place = places[index.index()];
        if (place.key.isProperty() || place.key == Slot::MapKey || place.key == Slot::Value)
            flow(place.stored, shown);
    });
    // What it inherits is printed too, but for its constructor.
    Node above = newUnboundedNode();
    flow(storedIn(object, Slot::Prototype), above);
    watch(above, [=, this](Object prototype) {
        if (at(prototype).isPrimitive() || isUnknown(prototype))
            return;
        flow(storedIn(prototype, Slot::Prototype), above);
        if (!at(object).isError)
            mayPrintWhatIsAddedTo(step, prototype);
        watch(storedKeysOf(prototype), [=, this](Object index) {
            if (const Place& place = places[index.index()]; place.key.isProperty() && place.key != keyOf(BuiltinNames::constructor))
                flow(place.stored, shown);
        });
    });

    Node self = nodeOf(object);
    for (Key key : { Key::anyText(), Key::anySymbol() }) {
        watch(foundIn(object, key, Depth::WithoutBuiltinMembers), [=, this](Object found) {
            if (at(found).kind == ObjectKind::Getter)
                callModel(found, BuiltinCallMode::Get, { step, self, { }, { }, { }, shown });
        });
    }
    // These are converted, and they are the only ones for which a getter of a prototype runs, if unknown code has defined one.
    auto ask = [&](Key key) {
        Node found = stale(foundIn(object, key, std::ranges::contains(m_errorsOfEngine, self) ? Depth::OwnWithoutBuiltinMembers : Depth::WithoutBuiltinMembers));
        convert(step, select(step, found, [](auto& data) { return !data.isAccessor(); }));
        watch(found, [=, this](Object accessor) {
            if (isUnknownProperty(accessor))
                add(shown, worldOf(step, accessor));
            else if (at(accessor).kind == ObjectKind::Getter)
                convert(step, get(step, self, key));
        });
    };
    ask(keyOf(BuiltinNames::message));
    if (!data.isError) {
        for (Key key : { keyOf(BuiltinNames::name), keyNamed("sourceURL"_s), keyNamed("line"_s), keyOf(BuiltinNames::toStringTagSymbol), keyOf(BuiltinNames::size), keyOf(BuiltinNames::length) })
            ask(key);
    }

    auto isAnyOf = [&](std::initializer_list<BuiltinClassID> classes) { return std::ranges::contains(classes, data.builtinClass); };
    if (isAnyOf({ BuiltinClasses::Map, BuiltinClasses::Set, BuiltinClasses::WeakMap, BuiltinClasses::WeakSet, BuiltinClasses::MapIterator, BuiltinClasses::SetIterator }))
        flow(iterate(step, self), shown);
    else if (data.is(BuiltinClasses::AggregateError))
        flow(iterate(step, get(step, printed, BuiltinNames::errors)), shown);
    else if (data.isOfHost || isAnyOf({ BuiltinClasses::Date, BuiltinClasses::RegExp, BuiltinClasses::String, BuiltinClasses::Number, BuiltinClasses::Boolean })) {
        Node json = invoke(step, self, BuiltinNames::toJSON);
        flow(json, shown);
        // It may be handed to JSON.stringify().
        whenFilled(foundIn(object, keyOf(BuiltinNames::toJSON), Depth::WithoutBuiltinMembers), [=, this] { escape(step, json); });
        convert(step, self);
    }
    return step;
}

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
