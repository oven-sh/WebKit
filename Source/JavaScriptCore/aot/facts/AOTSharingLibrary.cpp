/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharingFlow.h"

#if ENABLE(AOT)

#include "AOTProgramTables.h"

// What Limits::tellsLibraryApart adds: the values of the library, the Local object, and the ways from one thread to another that
// go through the library. See "The library on other threads" in docs/Threads.md.

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

void Flow::prepareLocalCode()
{
    for (Node* node : { &m_local, &m_locallyExposed, &m_runsLocalCode, &m_keptByLibrary, &m_hooksLibrary, &m_hasListeners, &m_leaksHost, &m_mayHoldGlobalObject, &m_patchesModules, &m_holdsObjectOfLibrary, &m_storesObjectInUnknown, &m_runsExportWithoutRow, &m_mayReachCommonObject, &m_copiesFromUnknown, &m_hooksLoader, &m_laysHooks, &m_usesInstanceWithoutRow, &m_libraryWritesToOperands })
        *node = newUnboundedNode();
    for (Object* object : { &m_leakedBuiltins, &m_writesToUnknownPrototypes, &m_spelledInStrings, &m_writesToLibrary, &m_writesToBuiltins, &m_readFromUnknown, &m_readFromLocal })
        *object = newObject(ObjectKind::Plain);
    localCode = newActivation({ }, Side::Thread, { });
    localStep = newStep(localCode, { }, 0, newUnboundedNode());
    flow(at(localStep).thrown, m_local);
    if (!tellsLibraryApart()) {
        if (mayListenForUncaught)
            raise(m_hasListeners);
        return;
    }

    watch(m_local, [this](Object object) { handToLocalCode(object); });
    watch(m_locallyExposed, [this](Object object) { raiseLocalReach(object, Reach::Exposed); });
    whenFilled(m_hooksLibrary, [this] {
        didRunUnknownCode(localStep);
        add(m_escapedIndirectly, localObject);
        flow(m_local, m_escapedIndirectly);
    });
    watch(m_keptByLibrary, [this](Object object) {
        if (at(object).isPrimitive())
            return;
        auto lose = [this, object] {
            add(m_escaped, object);
            raise(m_hooksLibrary);
        };
        if (at(object).kind != ObjectKind::Closure)
            return lose();
        whenLibraryMayWriteTo(object, WTF::move(lose));
        add(m_exposed, object);
        add(passesForUnknown(object), localObject);
        whenFilled(m_runsLocalCode, [this, object] {
            keptByLibrary.append(object);
            add(m_locallyExposed, object);
        });
        // It is called on whatever keeps it.
        if (program.at(at(object).function).thisParameterIndex())
            flow(m_unknown, m_leaksHost);
    });

    findHooks();
    flow(m_hooksStackTraces, m_hooksLibrary);
    flow(m_libraryWritesToOperands, m_storesObjectInUnknown);
    flow(m_climbsFromUnknown, m_holdsObjectOfLibrary);
    whenBothFilled(m_holdsObjectOfLibrary, m_storesObjectInUnknown, [this] {
        raise(m_hooksLibrary);
        // An instance may lead to its module.
        flow(m_runsExportWithoutRow, m_patchesModules);
    });
    flow(m_patchesModules, m_hooksLibrary);
    flow(m_hooksLoader, m_patchesModules);
    flow(m_mayFindThreadUnseen, m_leaksHost);
    whenFilled(m_leaksHost, [this] {
        raise(m_hooksLibrary);
        if (mayListenForUncaught)
            raise(m_hasListeners);
    });
    whenFilled(m_mayHoldGlobalObject, [this] {
        raise(m_holdsObjectOfLibrary);
        for (BuiltinID member : builtins.membersOf(Builtins::GlobalThis)) {
            const Builtin& entry = builtins.at(member);
            if (entry.kind == BuiltinKind::Namespace && entry.name)
                whenFilled(join({ }, { foundIn(m_takenFromUnknown, keyOf(entry.name), Depth::Own), m_takesAnyNameFromUnknown }), [this, member] { mayHoldAsUnknown(builtins.canonicalID(member)); });
        }
    });
    for (const BuiltinUseRecord& use : facts.builtinUses()) {
        if (builtins.at(BuiltinID(use.builtin)).flags.contains(BuiltinFlag::LoadsModuleByName))
            raise(m_leaksHost);
    }
    for (BuiltinMark mark : { BuiltinMark::IsRequireThatLoaderCalls, BuiltinMark::IsResolverThatLoaderCalls }) {
        for (const BuiltinMarkedEntry& entry : builtins.marked(mark)) {
            if (isSeenWritten(entry.builtin))
                raise(m_hooksLoader);
        }
    }
    for (const BuiltinMarkedEntry& entry : builtins.marked(BuiltinMark::NamesCommonObject)) {
        Key key = keyOf(builtins.at(entry.builtin).name);
        Node isNamed = join({ }, { foundIn(m_takenFromUnknown, key, Depth::Own), m_takesAnyNameFromUnknown, storedIn(m_writesToUnknown, key), m_copiesFromUnknown });
        flow(isNamed, m_holdsObjectOfLibrary);
        whenBothFilled(m_mayReachCommonObject, isNamed, [this] { raise(m_hooksLibrary); });
    }
    // These have several names each.
    for (BuiltinMark mark : { BuiltinMark::IsListOfStrings, BuiltinMark::ConvertsWhatIsStored }) {
        for (const BuiltinMarkedEntry& entry : builtins.marked(mark)) {
            if (isSeenWritten(entry.builtin))
                raise(m_leaksHost);
        }
    }

    for (uint32_t index = 0; index < program.modules.size(); ++index) {
        const Module& module = program.modules[index];
        BuiltinID entry = module.runtimeModule ? builtins.namespaceOf(module.runtimeModule) : BuiltinID();
        if (!entry)
            continue;
        m_entriesOfModules.set(entry.index());
        if (facts.linked().modulesWhoseValueStaysIn.get(index))
            continue;
        flow(m_leaksHost, patchesOf(entry));
        // Link takes anything to happen to its exports, so they can be made read-only behind its back.
        if (module.kind == ModuleKind::RuntimeSource && module.body)
            m_lockableModules.set(entry.index());
    }
}

// The marks of an entry hold for its members too.
Flow::Confinement Flow::confinementOf(BuiltinID id) const
{
    id = builtins.canonicalID(id);
    bool isOfEngine = builtins.at(id).origin == BuiltinOrigin::Engine;
    if (builtins.letsInUnseenCodeWhenCalled(id) || (isOfEngine && builtins.has(BuiltinMark::NeedsThreads, id)))
        return Confinement::Unknown;
    for (; id && !builtins.at(id).flags.contains(BuiltinFlag::IsGlobalObject); id = builtins.at(id).holder) {
        if (builtins.has(BuiltinMark::KeepsOperandsForAllThreads, id))
            return Confinement::KeepsForAll;
        if (builtins.has(BuiltinMark::ReachesOtherThreads, id))
            return Confinement::Unknown;
        if (builtins.has(BuiltinMark::StaysOnCallingThread, id))
            return Confinement::Stays;
    }
    return isOfEngine ? Confinement::Stays : Confinement::Unmarked;
}

Object Flow::worldOf(Step step, BuiltinID id)
{
    return confinementOf(id) == Confinement::Stays ? worldOf(step) : unknownObject;
}

Object Flow::worldOf(Step step, Object unknown)
{
    if (unknown == unknownObject || unknown == unknownProperty)
        return unknownObject;
    return unknown == localObject || unknown == localProperty ? localObject : worldOf(step);
}

// The Local object.

// Any number of threads can hand it the same function, as long as that is only called.
void Flow::handToLocalCode(Object object)
{
    if (at(object).kind != ObjectKind::Closure || at(object).side != Side::Main)
        return raiseLocalReach(object, Reach::Escaped);
    add(passesForUnknown(object), localObject);
    raiseLocalReach(object, Reach::Exposed);
    whenLibraryMayWriteTo(object, [this, object] { raiseLocalReach(object, Reach::Escaped); });
}

// A method of the library keeps its state on its receiver, and a function can be given such methods.
void Flow::whenLibraryMayWriteTo(Object closure, WTF::Function<void()>&& function)
{
    Node reasons = join({ }, { m_libraryWritesToOperands });
    watch(storedKeysOf(closure), [this, reasons](Object index) {
        const Place& place = places[index.index()];
        if (place.key == Slot::Prototype || (place.key.isProperty() && place.key != keyOf(BuiltinNames::prototype)))
            whenFilled(select({ }, place.stored, [](auto& data) { return !data.isPrimitive() && (data.kind != ObjectKind::Builtin || data.isOfHost); }), [this, reasons] { raise(reasons); });
    });
    whenFilled(reasons, WTF::move(function));
}

// Where it expects an object it seldom refuses a function.
bool Flow::libraryMayAddToFunction(Key key)
{
    BuiltinName name = builtinNameOf(key);
    if (name == BuiltinNames::prototype || (name && builtins.findOwnMember(Builtins::FunctionPrototype, name)))
        return false;
    return key.isWildcard() || m_namesWrittenByLibrary.contains(key.bits());
}

// A function that is not followed is called on something that it was not found on.
void Flow::didBorrowMethodFor(Node receiver)
{
    watch(tellsLibraryApart() ? receiver : Node(), [this](Object object) {
        const ObjectData& data = at(object);
        if (data.kind == ObjectKind::Unknown || data.kind == ObjectKind::Builtin)
            raise(m_holdsObjectOfLibrary);
        if (data.kind == ObjectKind::Unknown || data.kind == ObjectKind::Builtin || data.kind == ObjectKind::Closure)
            raise(m_libraryWritesToOperands);
    });
}

// As in forEach(method, receiver).
void Flow::mayPassReceiver(const Call& call)
{
    // The arguments that a built-in makes up are not the program's choice.
    if (!tellsLibraryApart() || call.rest == m_unknown || call.rest == m_localValue || !objectsOf(m_libraryWritesToOperands).empty())
        return;
    for (unsigned i = 0; i <= call.arguments.size(); ++i) {
        Node methods = select({ }, call.argument(i), [](auto& data) { return data.kind == ObjectKind::Unknown; });
        Node receivers = select({ }, argumentsFrom(call, i + 1), [](auto& data) { return data.kind == ObjectKind::Unknown || (data.kind == ObjectKind::Closure && data.side == Side::Main); });
        whenBothFilled(methods, receivers, [this] { raise(m_libraryWritesToOperands); });
    }
}

void Flow::willTakeEveryProperty(Node source)
{
    watch(tellsLibraryApart() ? source : Node(), [this](Object object) {
        flow(inheritsFromUnknown(object), m_copiesFromUnknown);
        if (at(object).isMadeByProgram())
            flow(changesByUnknownCode(object, Side::Main), m_copiesFromUnknown);
    });
}

bool Flow::mayOverlap(Key first, Key second)
{
    auto isOfList = [&](Key key) { return key == Key::element() || key == keyOf(BuiltinNames::length); };
    auto covers = [&](Key key, Key other) { return !key || key == Slot::Prototype || (key.isWildcard() && key.kind() == other.kind()); };
    return first == second || (isOfList(first) && isOfList(second)) || covers(first, second) || covers(second, first);
}

// Without a call in the program: by an accessor, a conversion, a loop or an await.
bool Flow::runsCodeWhenRead(Object object)
{
    return at(object).isAccessor() || std::ranges::any_of(at(object).places, [&](uint32_t index) {
        Key key = places[index].key;
        bool isCalled = key.isWildcard() || key.kind() == Key::Kind::Symbol || std::ranges::contains(std::initializer_list<BuiltinName> { BuiltinNames::then, BuiltinNames::toJSON, BuiltinNames::toString, BuiltinNames::valueOf }, builtinNameOf(key));
        return isCalled && std::ranges::any_of(objectsOf(places[index].stored), [&](Object content) { return at(content).isFunction() || isUnknown(content); });
    });
}

void Flow::raiseLocalReach(Object object, Reach reach)
{
    ObjectData& data = at(object);
    if (object == unknownObject || object == unknownProperty || data.is(BuiltinClasses::Thread) || data.is(BuiltinClasses::ThreadLocal))
        return raise(m_hooksLibrary);
    if (object == m_aboveUnknown || object == m_maybeAboveUnknown || data.entry)
        return raiseReach(object, reach);
    if (data.kind == ObjectKind::Builtin && reach == Reach::Escaped) {
        didLeakBuiltin(data.builtin);
        if (confinementOf(data.builtin) != Confinement::Stays)
            raise(m_hooksLibrary);
    }
    if (data.kind == ObjectKind::Instance)
        reach = Reach::Escaped;
    if (!data.isMadeByProgram() || data.localReach >= reach)
        return;

    bool wasFollowed = std::exchange(data.localReach, reach) == Reach::Followed;
    if (reach == Reach::Escaped) {
        for (Side side : { Side::Main, Side::Thread })
            add(changesByUnknownCode(object, side), localProperty);
    }
    didRaiseReach(object, reach, localObject);
    if (!wasFollowed)
        return;
    for (Side side : { Side::Main, Side::Thread }) {
        watch(changesByUnknownCode(object, side), [this, side](Object property) {
            if (property == unknownProperty)
                side == Side::Main ? add(m_escapedIndirectly, localObject) : raise(m_hooksLibrary);
        });
    }
    if (data.isFunction())
        callObject(object, nodeOf(object), { localStep, m_localValue, { }, m_localValue, { }, m_local, true });
    else if (data.coroutine)
        addEdge(localStep, data.coroutine, EdgeKind::Call);
}

void Flow::mayHoldAsUnknown(BuiltinID id)
{
    if (!tellsLibraryApart())
        return;
    const Builtin& entry = builtins.at(id);
    if (entry.flags.contains(BuiltinFlag::IsGlobalObject) || (entry.origin == BuiltinOrigin::Host && confinementOf(id) != Confinement::Stays))
        raise(m_leaksHost);
    if (std::ranges::any_of(builtins.membersOf(id), [&](BuiltinID member) { return builtins.has(BuiltinMark::KeepsOperandsForAllThreads, member); }))
        raise(m_hooksLibrary);
    if (entry.kind != BuiltinKind::Method && !entry.flags.contains(BuiltinFlag::IsLockedObject))
        raise(m_holdsObjectOfLibrary);
}

void Flow::didReadUnknown(Object world, Key key)
{
    if (!tellsLibraryApart() || (!key.isProperty() && key.kind() != Key::Kind::Private))
        return;
    raise(willStoreIn(world == localObject ? m_readFromLocal : m_readFromUnknown, key));
    if (key == Key::anySymbol())
        raise(m_holdsObjectOfLibrary);
}

// It may be a method or a constant of the library, which other threads get too.
void Flow::didStoreObjectInUnknown(Object world, Key key)
{
    if (key.kind() == Key::Kind::Slot && key != Slot::Prototype)
        return;
    raise(m_storesObjectInUnknown);
    BuiltinName name = builtinNameOf(key);
    if (key.isWildcard() || key == Slot::Prototype || isNameOnObjectPrototype(key) || (name && builtins.findOwnMember(Builtins::FunctionPrototype, name)))
        return raise(m_holdsObjectOfLibrary);
    flow(foundIn(world == localObject ? m_readFromUnknown : m_readFromLocal, key, Depth::Own), m_hooksLibrary);
    threadsMayMeetInLocalCode |= world == localObject;
}

// Values of the library.

BuiltinID Flow::rootOf(BuiltinID entry) const
{
    while (builtins.at(entry).holder && !builtins.at(builtins.at(entry).holder).flags.contains(BuiltinFlag::IsGlobalObject))
        entry = builtins.at(entry).holder;
    if (BuiltinID same = builtins.at(entry).effectsLike)
        return rootOf(same);
    return entry;
}

Node Flow::patchesOf(BuiltinID entry)
{
    return m_patches.ensure(rootOf(entry).index(), [&] { return join({ }, { m_patchesModules }); }).iterator->value;
}

Node Flow::seenPatchesOf(BuiltinID entry)
{
    return m_seenPatches.ensure(rootOf(entry).index(), [&] { return join({ }, { m_hooksLoader }); }).iterator->value;
}

// Filled if that member may not be what the table says.
Node Flow::replacementsOf(BuiltinID member)
{
    return join({ }, { patchesOf(member), foundIn(m_writesToLibrary, keyOf(builtins.at(member).name), Depth::Own) });
}

// A member that a thread uses is locked if only code that is not followed may replace it. The node is filled if it stays open after
// all, and may be replaced. There is none if it cannot be locked.
Node Flow::lockFor(Step step, BuiltinID member)
{
    bool isGlobal = builtins.isUnder(member, Builtins::GlobalThis);
    if (worldOf(step) != localObject || !(builtins.has(BuiltinMark::OnlyForwardsToNativeCode, member) || (leavesOutHooks() && isGlobal && member != Builtins::GlobalThis && isObjectKind(builtins.at(member).kind))))
        return { };
    if (Node known = m_locks.get(member.index()))
        return known;
    const Builtin& entry = builtins.at(member);
    Key key = keyOf(entry.name);
    Node isOpen = newUnboundedNode();
    Node isNamed = join({ }, { foundIn(m_writesToLibrary, key, Depth::Own) });
    // The names of methods are common words, so the program must also have an instance or name the class.
    Node mayHaveHolder = m_unknown;
    if (builtins.has(BuiltinMark::DescribesInstances, entry.holder))
        mayHaveHolder = join({ }, { m_runsExportWithoutRow, m_usesInstanceWithoutRow, storedIn(m_readFromUnknown, keyOf(builtins.at(builtins.at(entry.holder).effectsLike).name)) });
    // The string is as in wrap(console, "log").
    Node isSpelled = join({ }, { storedIn(m_writesToUnknown, key), entry.holder == Builtins::GlobalThis ? Node() : storedIn(m_spelledInStrings, key) });
    for (BuiltinID alias : builtins.membersOf(entry.holder)) {
        if (builtins.at(alias).effectsLike == entry.holder)
            flow(storedIn(m_writesToUnknown, keyOf(builtins.at(alias).name)), isSpelled);
    }
    whenBothFilled(mayHaveHolder, isSpelled, [this, isNamed] { raise(isNamed); });
    if (isGlobal) {
        auto open = facts.builtinMembersLeftOpen();
        auto found = std::ranges::find(open, member, &BuiltinLeftOpen::member);
        if (found == open.end() || (found->reason != ReasonBuiltinStaysOpen::IsWrittenThroughLostBuiltins && found->reason != ReasonBuiltinStaysOpen::HolderIsLetGoByProgram))
            return { };
        flow(isNamed, isOpen);
        watch(storedKeysOf(objectOf(entry.holder)), [=, this](Object place) {
            if (mayOverlap(places[place.index()].key, key))
                raise(isOpen);
        });
    } else if (m_lockableModules.get(rootOf(member).index()))
        whenBothFilled(replacementsOf(member), join({ }, { isNamed, seenPatchesOf(member) }), [this, isOpen] { raise(isOpen); });
    else
        return { };
    m_locks.add(member.index(), isOpen);
    return isOpen;
}

Node Flow::lockedMemberFor(Step step, Object holder, Key key, Node& isOpen)
{
    const ObjectData& data = at(holder);
    BuiltinID id = data.kind == ObjectKind::Builtin ? data.builtin : data.part == PartOfEntry::Whole ? data.entry : BuiltinID();
    BuiltinID member = id && tellsLibraryApart() && builtinNameOf(key) ? builtins.findOwnMember(id, builtinNameOf(key)) : BuiltinID();
    if (!member || builtins.isUnder(member, Builtins::GlobalThis) == !!data.entry || !(isOpen = lockFor(step, member)))
        return { };
    return data.entry ? valueOfLibrary(member) : nodeOf(objectOf(member));
}

Vector<BuiltinID> Flow::membersToLock()
{
    Vector<BuiltinID> members;
    for (auto& lock : m_locks) {
        BuiltinID member(static_cast<uint32_t>(lock.key));
        if (objectsOf(lock.value).empty() && (builtins.isUnder(member, Builtins::GlobalThis) || !objectsOf(patchesOf(member)).empty()))
            members.append(member);
    }
    return members;
}

// Like lockFor(), for what a thread without hooks looks for on a built-in prototype, whether or not it is there.
Node Flow::lockName(Object prototype, Key key)
{
    BuiltinID holder = at(prototype).builtin;
    const Builtin& entry = builtins.at(holder);
    bool isFound = entry.flags.contains(BuiltinFlag::HasLockedMembers) || builtins.isUnder(holder, Builtins::GlobalThis) || builtins.has(BuiltinMark::RunsOnlyHooks, holder);
    if (entry.kind != BuiltinKind::Prototype || entry.scope != BuiltinScope::Realm || !isFound || !(key.isProperty() || key == Slot::Prototype))
        return { };
    if (std::ranges::contains(facts.builtinMembersLeftOpen(), ReasonBuiltinStaysOpen::NoLockIsLaid, &BuiltinLeftOpen::reason))
        return { };

    BuiltinName name = builtinNameOf(key);
    uint32_t number = ProgramTables::numberOfEveryName;
    if (key == Slot::Prototype)
        number = ProgramTables::numberOfPrototypeLink;
    else if (key.kind() == Key::Kind::Symbol && name)
        number = ProgramTables::numberOfSymbol(name.index());
    else if (key.kind() == Key::Kind::Symbol) {
        number = ProgramTables::numberOfEverySymbol;
        key = Key::anySymbol();
    } else if (key.kind() == Key::Kind::Text && key.number() >= Key::firstName) {
        StringID text(key.number() - Key::firstName);
        if (program.isOpened(holder, text))
            return { };
        number = ProgramTables::numberOfNameTakenForAbsent(program.string(text));
    }
    bool locksAll = number == ProgramTables::numberOfEveryName;
    if (locksAll) {
        // Packages add to the others.
        auto isOf = [&](BuiltinClassID base) { return entry.instanceClass && builtins.isSameOrSubclassOf(entry.instanceClass, base); };
        if (program.isSomeNameOpenedOn(holder) || !(entry.origin == BuiltinOrigin::Host || isOf(BuiltinClasses::Error) || isOf(BuiltinClasses::TypedArray) || isOf(BuiltinClasses::ArrayBuffer)))
            return { };
    }
    if (std::ranges::any_of(builtins.membersOf(holder), [&](BuiltinID member) { return (locksAll || (builtins.at(member).name && mayOverlap(keyOf(builtins.at(member).name), key))) && isSeenWritten(member); }))
        return { };

    uint64_t word = ProgramTables::encodeAbsentName(holder.index(), number);
    if (Node known = m_lockedNames.get(word))
        return known;
    Node isOpen = newUnboundedNode();
    m_lockedNames.add(word, isOpen);
    if (key.kind() == Key::Kind::Text && key.number() >= Key::firstName)
        m_textsOfLockedNames.append(key);
    for (Object written : { prototype, m_writesToLibrary, m_writesToUnknownPrototypes }) {
        watch(storedKeysOf(written), [=, this](Object place) {
            if (locksAll || mayOverlap(places[place.index()].key, key))
                raise(isOpen);
        });
    }
    Node isSpelled = locksAll ? m_unknown : join({ }, { storedIn(m_writesToUnknown, key), storedIn(m_spelledInStrings, key) });
    Node mayHavePrototype = join({ }, { storedIn(m_leakedBuiltins, Key(Key::Kind::Field, holder.index())) });
    // As in Object.defineProperty(root.BigInt.prototype, "toJSON", ...).
    if (!locksAll && entry.holder && builtins.at(entry.holder).name)
        flow(storedIn(m_readFromUnknown, keyOf(builtins.at(entry.holder).name)), mayHavePrototype);
    whenBothFilled(mayHavePrototype, isSpelled, [this, isOpen] { raise(isOpen); });
    return isOpen;
}

void Flow::didWriteToPrototype(Node prototypes, Key key)
{
    whenFilled(select({ }, prototypes, [](auto& data) { return data.kind == ObjectKind::Unknown; }), [this, key] { raise(willStoreIn(m_writesToUnknownPrototypes, key)); });
}

Vector<uint64_t> Flow::namesToLock()
{
    if (!leavesOutHooks())
        return { };
    Vector<uint64_t> names { ProgramTables::markOfThreadsWithoutHooks };
    for (auto& lock : m_lockedNames) {
        if (objectsOf(lock.value).empty())
            names.appendList({ lock.key, ProgramTables::encodeAbsentName(lock.key >> 32, ProgramTables::numberOfPrototypeLink) });
    }
    return names;
}

// A program that calls a method which nothing has counts on code that is not followed to add it.
bool Flow::locksMissingMethod()
{
    return std::ranges::any_of(m_textsOfLockedNames, [&](Key key) { return m_calledNames.contains(key.number()) && !m_namesOfFoundMethods.contains(key.number()); });
}

// This is about what the program means to do. The answers are safe whatever hooks it lays.
void Flow::findHooks()
{
    for (ASCIILiteral event : { "rejectionHandled"_s, "uncaughtException"_s, "uncaughtExceptionMonitor"_s, "unhandledRejection"_s }) {
        if (StringID text = program.strings.find(byteCast<uint8_t>(event.span())))
            flow(storedIn(m_spelledInStrings, keyOf(text)), m_laysHooks);
    }
    for (const BuiltinMarkedEntry& entry : builtins.marked(BuiltinMark::LaysHook)) {
        if (builtins.at(entry.builtin).holder)
            flow(storedIn(m_readFromUnknown, keyOf(builtins.at(entry.builtin).name)), m_laysHooks);
    }
}

// See JSC::copyOfFailure().
void Flow::willCopyFailure(Step step, Node thrown)
{
    Node copied = join(step, { thrown });
    Node objects = select(step, copied, [](auto& data) { return !data.isPrimitive(); });
    whenFilled(objects, [=, this] {
        access({ step, objects, { }, AccessKind::Read, true, { }, { } });
        Node errors = join(step, { select(step, thrown, [](auto& data) { return !data.isPrimitive(); }), select(step, objects, [](auto& data) { return data.kind != ObjectKind::Plain; }) });
        for (BuiltinName name : { BuiltinNames::name, BuiltinNames::message })
            convert(step, get(step, errors, keyOf(name), Depth::WithoutBuiltinMembers));
        flow(get(step, objects, Key::anyText(), Depth::OwnWithoutBuiltinMembers), copied);
    });
}

// One value stands for them all. If the program does anything else with one than call those methods, they are also Local objects.
Node Flow::newInstanceOfLibrary(BuiltinID rows, const Call& call)
{
    if (worldOf(call.step) == unknownObject) {
        callUnknown(call);
        return { };
    }
    whenFilled(m_usesInstanceWithoutRow, [=, this] { callUnknown(call, localObject); });
    return valueOfLibrary(rows);
}

Node Flow::valueOfLibrary(BuiltinID entry, PartOfEntry part)
{
    entry = builtins.canonicalID(entry);
    if (BuiltinID same = builtins.at(entry).effectsLike; same && builtins.at(same).kind == BuiltinKind::Namespace)
        entry = same;
    if (builtins.has(BuiltinMark::LaysHook, entry))
        raise(m_laysHooks);
    Confinement confinement = confinementOf(entry);
    if (confinement == Confinement::Unmarked)
        raise(m_patchesModules);
    if (confinement == Confinement::Unmarked || confinement == Confinement::Unknown)
        return m_unknown;
    if (builtins.has(BuiltinMark::LeadsToCommonObject, entry))
        raise(m_mayReachCommonObject);
    if (builtins.has(BuiltinMark::WritesToOperands, entry))
        raise(m_libraryWritesToOperands);
    return nodeOf(m_valuesOfLibrary.ensure(wordOf(entry.index(), static_cast<uint32_t>(part)), [&] {
        Object object = newObject(ObjectKind::Unknown);
        at(object).entry = entry;
        at(object).part = part;
        // It may be undefined.
        at(nodeOf(object)).isNeverNullish = false;
        return object;
    }).iterator->value);
}

bool Flow::isOfModuleOfLibrary(BuiltinID id) const
{
    for (id = builtins.canonicalID(id); id && !builtins.at(id).flags.contains(BuiltinFlag::IsGlobalObject); id = builtins.at(id).holder) {
        if (!builtins.at(id).holder)
            return m_entriesOfModules.get(id.index());
    }
    return false;
}

Node Flow::valueOfModule(ModuleID id)
{
    RuntimeModuleID module = program.at(id).runtimeModule;
    if (!module || !tellsLibraryApart())
        return { };
    BuiltinID entry = builtins.namespaceOf(module);
    if (entry && isOfModuleOfLibrary(entry))
        return valueOfLibrary(entry);
    // It stands for a global.
    raise(m_leaksHost);
    return m_unknown;
}

Node Flow::memberOfLibrary(Object object, Key key)
{
    Place& place = places[placeOf(object, key)];
    Node found = place.stored;
    if (std::exchange(place.isThereFromBirth, true))
        return found;
    BuiltinID entry = at(object).entry;
    bool isWhole = at(object).part == PartOfEntry::Whole;
    BuiltinName name = builtinNameOf(key);
    BuiltinID member = isWhole && name ? builtins.findOwnMember(entry, name) : BuiltinID();
    if (describesInstances(object)) {
        flow(member ? replacementsOf(member) : m_unknown, m_usesInstanceWithoutRow);
        flow(member ? valueOfLibrary(member) : Node(), found);
        return found;
    }
    // Only a module or the environment is known to be out of the reach of what has not been seen to get it.
    Node changes;
    if (member && builtins.at(entry).kind == BuiltinKind::Namespace)
        changes = replacementsOf(member);
    else {
        changes = join({ }, { patchesOf(entry), foundIn(m_writesToLibrary, key, Depth::Own) });
        if (!builtins.has(BuiltinMark::ConvertsWhatIsStored, entry))
            flow(join({ }, { m_hooksLibrary, foundIn(m_writesToUnknown, key, Depth::Own) }), changes);
    }
    whenFilled(changes, [this, found] { add(found, libraryProperty); });
    if (!member || !builtins.at(member).effectsLike)
        flow(foundIn(m_writesToBuiltins, key, Depth::Own), found);

    if (key != Slot::Prototype && (builtins.has(BuiltinMark::ConvertsWhatIsStored, entry) || builtins.has(BuiltinMark::HoldsOnlyPrimitives, entry))) {
        flow(m_string, found);
        flow(m_number, found);
        flow(foundIn(objectOf(Builtins::ObjectPrototype), key, Depth::Own), found);
    } else if (key.isWildcard() || key == Slot::Prototype || (isNameOnObjectPrototype(key) && name != BuiltinNames::toString))
        add(found, unknownProperty);
    else if (member) {
        auto overloads = builtins.overloadsOf(member);
        bool isObject = isObjectKind(builtins.at(member).kind);
        if (builtins.has(BuiltinMark::IsPrimitive, member) || (!isObject && !overloads.empty() && std::ranges::none_of(overloads, [&](auto& overload) { return typeOf(overload.result.type).mayBeObject(); })))
            flow(join({ }, { m_string, m_number }), found);
        else
            flow(isObject && !isOfModuleOfLibrary(member) ? nodeOf(objectOf(member)) : valueOfLibrary(member), found);
    } else if (isWhole && name == BuiltinNames::defaultKeyword)
        add(found, object);
    else if (isWhole && builtins.has(BuiltinMark::CopiesWhatIsWritten, entry) && key == keyNamed("write"_s))
        flow(valueOfLibrary(entry, PartOfEntry::Write), found);
    else
        flow(valueOfLibrary(entry, name == BuiltinNames::prototype ? PartOfEntry::Prototype : PartOfEntry::Other), found);
    return found;
}

void Flow::didLoseValueOfLibrary(Object object, Reach reach)
{
    if (describesInstances(object))
        return raise(m_usesInstanceWithoutRow);
    BuiltinID entry = at(object).entry;
    PartOfEntry part = at(object).part;
    bool isModule = part == PartOfEntry::Whole && builtins.at(entry).kind == BuiltinKind::Namespace;
    if (confinementOf(entry) == Confinement::KeepsForAll)
        raise(m_hooksLibrary);
    bool isClassWithRows = std::ranges::any_of(builtins.marked(BuiltinMark::DescribesInstances), [&](auto& rows) { return builtins.at(rows.builtin).effectsLike == entry; });
    if (isModule || isClassWithRows)
        raise(seenPatchesOf(entry));
    if (reach != Reach::Escaped && !isModule)
        return;
    // It may be a built-in under another name.
    raise(m_climbsFromUnknown);
    if (part == PartOfEntry::Prototype || part == PartOfEntry::Other)
        raise(m_hooksLibrary);
    flow(m_storesObjectInUnknown, patchesOf(entry));
    if (!isModule) {
        raise(m_runsExportWithoutRow);
        return;
    }
    raise(m_hooksLibrary);
    raise(patchesOf(entry));
    for (BuiltinID member : builtins.membersOf(entry)) {
        if (BuiltinID same = builtins.at(member).effectsLike; same && builtins.at(same).kind == BuiltinKind::Namespace)
            flow(valueOfLibrary(same), m_escaped);
    }
}

void Flow::storeInLibrary(Step step, Object object, Key key, Node value)
{
    BuiltinID entry = at(object).entry;
    if (describesInstances(object))
        return raise(m_usesInstanceWithoutRow);
    raise(seenPatchesOf(entry));
    if (builtins.has(BuiltinMark::ConvertsWhatIsStored, entry) && key.isProperty()) {
        convert(step, value);
        return;
    }
    didRunUnknownCode(step, worldOf(step));
    flow(value, m_keptByLibrary);
    // It may be a built-in under another name.
    if (key == Slot::Prototype) {
        raise(m_climbsFromUnknown);
        didWriteToUnknown(key);
    } else
        add(willStoreIn(m_writesToPrototypes, key), unknownProperty);
    whenFilled(select(step, value, [](auto& data) { return !data.isPrimitive(); }), [=, this] {
        raise(key == Slot::Prototype ? m_patchesModules : willStoreIn(m_writesToLibrary, key));
    });
}

void Flow::callLibrary(Object callee, const Call& given)
{
    Step step = given.step;
    Object world = worldOf(step);
    BuiltinID entry = at(callee).entry;
    PartOfEntry part = at(callee).part;
    BuiltinID row = part == PartOfEntry::Whole && !given.newTarget ? builtins.at(entry).effectsLike : BuiltinID();
    Call call = given;
    call.thisValue = select(step, given.thisValue, [=, this](auto& data) { return !data.entry || part != PartOfEntry::Whole || data.part != PartOfEntry::Whole || data.entry != rootOf(entry); });
    bool isMethod = builtins.has(BuiltinMark::DescribesInstances, builtins.at(entry).holder);
    if (!row || isMethod)
        didBorrowMethodFor(call.thisValue);
    call.newTarget = select(step, given.newTarget, [](auto& data) { return !data.entry; });

    if (part == PartOfEntry::Write) {
        touch(step, call.argument(0), AccessKind::Read);
        if (!call.arguments.isEmpty())
            call.arguments[0] = select(step, call.arguments[0], [](auto& data) { return !data.isView; });
        flow(m_number, std::exchange(call.result, { }));
    } else if (!row && confinementOf(entry) == Confinement::KeepsForAll) {
        didRunUnknownCode(step, world);
        Node operands = join(step, { call.thisValue, call.newTarget, argumentsFrom(call, 0) });
        flow(operands, m_keptByLibrary);
        // It may answer with what a callback has returned.
        whenFilled(select(step, operands, [](auto& data) { return !data.isPrimitive(); }), [=, this] { flow(valueOf(world), call.result); });
        flow(valueOfLibrary(entry, PartOfEntry::Other), call.result);
        return;
    } else if (row) {
        if (!builtins.has(BuiltinMark::OnlyForwardsToNativeCode, entry))
            didRunUnknownCode(step, world);
        at(step).runsLibrary = true;
        Call inner = call;
        inner.thisValue = { };
        followRows(row, BuiltinCallMode::Call, inner, world);
        // The row says nothing of what the library has made itself, such as a handle of a file.
        Node others = select(step, argumentsFrom(call, 0), [](auto& data) { return data.kind == ObjectKind::Unknown || data.isFunction(); });
        if (!builtins.has(BuiltinMark::OnlyForwardsToNativeCode, entry))
            whenFilled(others, [=, this] { escape(step, argumentsFrom(call, 0), world); });
        Node isOpen = lockFor(step, entry);
        whenFilled(join({ }, { isOpen ? isOpen : replacementsOf(entry), isMethod ? call.thisValue : Node() }), [=, this] { callUnknown(call, world); });
        if (world == unknownObject && std::ranges::any_of(builtins.overloadsOf(row), [&](auto& overload) { return typeOf(overload.result.type).isAnything(); }))
            raise(m_runsExportWithoutRow);
        return;
    }
    if (world == unknownObject)
        raise(m_runsExportWithoutRow);
    callUnknown(call, world);
}

// For a built-in of the host. False if it is left to its rows.
bool Flow::callByMarks(BuiltinID id, BuiltinCallMode mode, const Call& call)
{
    Step step = call.step;
    const Builtin& entry = builtins.at(id);
    if (builtins.has(BuiltinMark::MayLayListenerForUncaughtExceptions, id)) {
        Key event = call.argument(0) ? at(call.argument(0)).literal : Key();
        auto text = event.kind() == Key::Kind::Text && event.number() >= Key::firstName ? program.string(StringID(event.number() - Key::firstName)) : std::span<const uint8_t>();
        auto startsWith = [&](ASCIILiteral prefix) { return spanHasPrefix(text, byteCast<uint8_t>(prefix.span())); };
        didRunUnknownCode(step, worldOf(step));
        flow(call.thisValue, call.result);
        escape(step, select(step, call.thisValue, [](auto& data) { return data.kind != ObjectKind::Builtin; }));
        Node listeners = argumentsFrom(call, 0);
        // Only a thread that emits the event itself runs these, and that is unknown code.
        auto is = [&](ASCIILiteral name) { return equalSpans(text, byteCast<uint8_t>(name.span())); };
        if (startsWith("SIG"_s) || is("beforeExit"_s) || is("disconnect"_s) || is("message"_s)) {
            escape(step, listeners);
            flow(select(step, listeners, [this](auto& data) { return !data.isPrimitive() && (!data.function || program.at(data.function).thisParameterIndex()); }), m_leaksHost);
            return true;
        }
        flow(listeners, m_keptByLibrary);
        if (!is("warning"_s)) {
            raise(m_hasListeners);
            raise(m_laysHooks);
        }
        // The main thread hears of the failure of another while that still runs.
        threadsMayMeetInLocalCode |= text.empty() || startsWith("uncaught"_s);
        return true;
    }

    if (builtins.has(BuiltinMark::LaysHook, id))
        raise(m_laysHooks);
    Confinement confinement = confinementOf(id);
    if (confinement == Confinement::Unmarked && !entry.flags.contains(BuiltinFlag::IsCompilerHelper))
        flow(select({ }, call.result, [](auto& data) { return data.kind == ObjectKind::Unknown; }), m_leaksHost);
    bool isOfOneObject = !isObjectKind(entry.kind) && entry.holder && builtins.at(entry.holder).kind != BuiltinKind::Prototype;
    if (isOfOneObject && mode == BuiltinCallMode::Set) {
        flow(call.argument(0), m_keptByLibrary);
        if (builtins.has(BuiltinMark::IsListOfStrings, id))
            raise(m_leaksHost);
    }
    if (!isOfOneObject || mode != BuiltinCallMode::Get) {
        if (confinement == Confinement::KeepsForAll)
            flow(argumentsFrom(call, 0), m_keptByLibrary);
        return false;
    }
    if (builtins.has(BuiltinMark::IsPrimitive, id)) {
        flow(join({ }, { m_string, m_number }), call.result);
        return true;
    }
    if (builtins.has(BuiltinMark::IsListOfStrings, id)) {
        if (!listOfHost) {
            listOfHost = allocateInstance(unknownStep, BuiltinClasses::Array);
            add(willStoreIn(listOfHost, Key::element()), stringObject);
            whenFilled(m_leaksHost, [this] { add(m_escaped, listOfHost); });
        }
        flow(nodeOf(listOfHost), call.result);
        whenFilled(m_leaksHost, [=, this] { flow(m_unknown, call.result); });
        return true;
    }
    bool mayBeObject = std::ranges::any_of(builtins.overloadsOf(id), [&](auto& overload) { return typeOf(overload.result.type).mayBeObject(); });
    if (!mayBeObject || confinement == Confinement::Unmarked || confinement == Confinement::Unknown)
        return false;
    flow(valueOfLibrary(id), call.result);
    whenFilled(m_leaksHost, [=, this] { flow(valueOfLibrary(id), m_escaped); });
    return true;
}

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
