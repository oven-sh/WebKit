/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharingCheck.h"

#if ENABLE(AOT)

#include "AOTObject.h"
#include "AOTOperationScope.h"
#include "AOTSchemaRuntimeOperations.h"
#include "AOTStackTrace.h"
#include "AOTState.h"
#include "JSCInlines.h"
#include "JSMapInlines.h"
#include "JSSetInlines.h"
#include "JSThread.h"
#include "RegExpObject.h"
#include "TopExceptionScope.h"
#include "VMGroup.h"
#include <wtf/NeverDestroyed.h>
#include <wtf/text/MakeString.h>

namespace JSC { namespace AOT {

std::atomic<SharingCheck*> SharingCheck::s_running;
std::atomic<void (*)(const JSCell*)> Object::s_checkSharing;

namespace SharingCheckInternal {

using Kind = SharingEvent::Kind;
using Name = SharingEvent::Name;
using Time = uint64_t;
using ThreadID = uint64_t;

static constexpr Time never = std::numeric_limits<Time>::max();
static constexpr ThreadID mainThread = 0;
static constexpr ThreadID someOtherThread = std::numeric_limits<ThreadID>::max();

struct Key {
    friend bool operator==(Key, Key) = default;

    Name name { Name::None };
    uint32_t number { 0 };
};
static constexpr Key anyElement { Name::Computed };

enum class Effect : uint8_t { Uses, Inherits, Reads, Overwrites, ChangesStorage };

struct Site {
    ModuleID module;
    uint32_t line { 0 };
    uint32_t column { 0 };
};

struct Access {
    bool writes() const { return effect >= Effect::Overwrites; }
    bool disturbs(const Access& other) const
    {
        bool hasSameKey = key.name != Name::None && (key == other.key || other.key.name == Name::Any);
        return writes() && (hasSameKey || (effect == Effect::ChangesStorage && other.effect != Effect::Inherits));
    }

    Effect effect;
    Key key;
    bool isShared;
    bool isNative;
    ThreadID thread;
    Site site; // For native code, where its thread last was in compiled code.
    Time time { 0 };
};

struct Record : ThreadSafeRefCounted<Record> {
    bool isPublished() const { return publishedAt != never; }

    struct Holder {
        Ref<Record> record;
        Time since;
    };

    std::optional<VMIdentifier> rootVM;
    ThreadID owner { mainThread };
    std::optional<ThreadID> formerOwner;
    Time takenOverAt { never };
    // These are upper bounds. The second is set when two threads have touched it, because only then does it hand on what it holds.
    Time offeredAt { never };
    Time publishedAt { never };
    Vector<Holder> holders;
    std::array<Vector<Access>, 2> accesses; // By isShared.
};

struct LockedCell {
    JSCell* cell { nullptr };
    uint64_t extent { 0 };
};

static constinit thread_local bool isInCheck;
static constinit thread_local Site lastSite;
static constinit thread_local std::array<LockedCell, 8> lockedCells;

static String describe(Site site)
{
    return site.line ? makeString(displayPathOf(site.module), ':', site.line, ':', site.column) : "the start of the thread"_str;
}

static String describe(const Access& access)
{
    ASCIILiteral code = access.isNative ? " by native code after "_s : access.isShared ? " compiled as shared at "_s : " compiled for one thread at "_s;
    return makeString(access.writes() ? "a write"_s : "a read"_s, code, describe(access.site), " on thread "_s, access.thread);
}

template<typename... Parts>
[[noreturn]] static void fail(const Parts&... parts)
{
    dataLogLn("aot: sharing check failed: ", parts...);
    CRASH();
}

static bool isInHeap(JSValue value)
{
    return value && value.isCell() && (value.isObject() || value.asCell()->type() == CompiledEnvironmentType) && static_cast<uint8_t>(value.asCell()->cellState()) != frameCellState;
}

// These have no properties that are made on demand, and asking for one runs no code.
static bool isPlain(JSCell* cell)
{
    return cell->type() == CompiledObjectType || cell->type() == FinalObjectType || cell->type() == ArrayType;
}

// Compiled code takes the members of such an object for constants, whatever is added to it.
static bool mayBeBuiltIn(JSCell* cell)
{
    return std::ranges::contains(std::initializer_list<JSType> { ObjectType, JSFunctionType, InternalFunctionType, DerivedArrayType, DerivedStringObjectType, GlobalObjectType, GlobalProxyType }, cell->type());
}

// Differs after a property, an element or an entry is added or removed.
static uint64_t extentOf(JSCell* cell)
{
    auto pair = [](uint64_t high, uint32_t low) { return high << 32 | low; };
    switch (cell->type()) {
    case ArrayType:
    case FinalObjectType:
        return pair(cell->structure()->maxOffset() + 1, asObject(cell)->getArrayLength());
    case CompiledObjectType: {
        JSObject* extra = uncheckedDowncast<Object>(cell)->extraProperties();
        return extra ? pair(extra->structure()->maxOffset() + 1, extra->getArrayLength()) : 0;
    }
    case JSMapType:
        return uncheckedDowncast<JSMap>(cell)->size();
    case JSSetType:
        return uncheckedDowncast<JSSet>(cell)->size();
    default:
        return 0;
    }
}

static bool isAnyOf(StringView name, std::initializer_list<ASCIILiteral> names)
{
    return std::ranges::any_of(names, [&](ASCIILiteral other) { return name == other; });
}

static bool isIterator(JSCell* cell)
{
    return std::ranges::contains(std::initializer_list<JSType> { JSGeneratorType, JSAsyncGeneratorType, JSArrayIteratorType, JSMapIteratorType, JSSetIteratorType, JSStringIteratorType }, cell->type());
}

static bool inquire(JSObject* object, JSGlobalObject* globalObject, PropertyName name, PropertySlot& slot)
{
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(globalObject->vm());
    bool isFound = object->methodTable()->getOwnPropertySlot(object, globalObject, name, slot);
    scope.assertNoExceptionExceptTermination();
    return isFound;
}

// For the built-ins whose work compiled code may do by itself.
static std::optional<Effect> effectOfMethod(JSObject* receiver, UniquedStringImpl* uid)
{
    StringView name(uid);
    auto changesIf = [](bool changes) { return changes ? Effect::ChangesStorage : Effect::Reads; };
    if (isIterator(receiver)) {
        bool isGenerator = receiver->type() == JSGeneratorType || receiver->type() == JSAsyncGeneratorType;
        return name == "next"_s || (isGenerator && isAnyOf(name, { "return"_s, "throw"_s })) ? std::optional(Effect::ChangesStorage) : std::nullopt;
    }
    JSGlobalObject* realm = receiver->realmMayBeNull();
    auto inheritsItFrom = [&](const void* prototype) {
        JSValue actual = receiver->getPrototypeDirect();
        if (!actual.isCell() || actual.asCell() != prototype || isValidOffset(receiver->structure()->getConcurrently(uid)))
            return false;
        // What the program assigns there is enumerable.
        PropertySlot slot(actual, PropertySlot::InternalMethodType::VMInquiry, &realm->vm());
        return inquire(asObject(actual), realm, uid, slot) && slot.isValue() && slot.attributes() & PropertyAttribute::DontEnum && !isAnyOf(name, { "length"_s, "constructor"_s });
    };
    if (!realm)
        return std::nullopt;
    if (receiver->type() == ArrayType && inheritsItFrom(realm->arrayPrototype()))
        return changesIf(isAnyOf(name, { "push"_s, "pop"_s, "shift"_s, "unshift"_s, "splice"_s, "sort"_s, "reverse"_s, "fill"_s, "copyWithin"_s }));
    if (receiver->type() == JSPromiseType && inheritsItFrom(realm->promisePrototype()))
        return changesIf(isAnyOf(name, { "then"_s, "catch"_s, "finally"_s }));
    if (receiver->type() == RegExpObjectType && inheritsItFrom(realm->regExpPrototype()))
        return changesIf(isAnyOf(name, { "exec"_s, "test"_s }) && uncheckedDowncast<RegExpObject>(receiver)->regExp()->globalOrSticky());
    if (std::ranges::contains(std::initializer_list<JSType> { JSMapType, JSSetType, JSWeakMapType, JSWeakSetType, JSDateType }, receiver->type())) {
        JSValue prototype = receiver->getPrototypeDirect();
        if (prototype.isObject() && StringView(asObject(prototype)->classInfo()->className) != "Object"_s && mayBeBuiltIn(prototype.asCell()) && inheritsItFrom(prototype.asCell()))
            return changesIf(name.startsWith("set"_s) || name.startsWith("getOrInsert"_s) || isAnyOf(name, { "add"_s, "delete"_s, "clear"_s }));
    }
    return std::nullopt;
}

class Checker final : public SharingCheck {
public:
    static Checker& singleton()
    {
        static NeverDestroyed<Checker> checker;
        return checker;
    }

    Checker()
    {
        s_running.store(this, std::memory_order_release);
        Object::s_checkSharing = [](const JSCell* cell) { singleton().didLockShared(const_cast<JSCell*>(cell)); };
    }

    void check(Instance&, SharingEvent, JSValue object, JSValue value, uint32_t name);

private:
    void willStartThread(VM&, const ArgList&) final;
    void didMark(VM&) final;
    void didLock(JSCell*) final;
    void didLockShared(JSCell* cell) final { touchNatively(cell, Effect::Reads); }
    void willUnlock(const void*) final;

    Record& recordOf(VM&, JSCell*) WTF_REQUIRES_LOCK(m_lock);
    Record& recordOfVariable(VM&, Key) WTF_REQUIRES_LOCK(m_lock);
    void hold(VM&, Record& holder, JSValue) WTF_REQUIRES_LOCK(m_lock);
    void arrive(Record&, ThreadID) WTF_REQUIRES_LOCK(m_lock);
    void note(VM&, Record&, JSCell*, Access) WTF_REQUIRES_LOCK(m_lock);
    void touch(VM&, JSCell*, Access);
    bool touchNatively(JSCell*, Effect);

    // Nothing is locked or allocated in the heap under it.
    Lock m_lock;
    Time m_now WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    HashMap<JSCell*, RefPtr<Record>> m_cells WTF_GUARDED_BY_LOCK(m_lock);
    HashMap<std::pair<uint64_t, uint32_t>, RefPtr<Record>> m_variables WTF_GUARDED_BY_LOCK(m_lock);
};

Record& Checker::recordOf(VM& vm, JSCell* cell)
{
    RefPtr<Record>& record = m_cells.add(cell, nullptr).iterator->value;
    if (!record || record->rootVM != vm.rootVM().identifier()) {
        record = adoptRef(*new Record);
        record->rootVM = vm.rootVM().identifier();
        VM& maker = cell->owningVM();
        record->owner = &maker == &vm ? JSThread::currentID(vm) : &maker == &vm.rootVM() ? mainThread : someOtherThread;
    }
    return *record;
}

Record& Checker::recordOfVariable(VM& vm, Key key)
{
    RefPtr<Record>& record = m_variables.add({ vm.rootVM().identifier().toUInt64(), key.number }, nullptr).iterator->value;
    if (!record) {
        record = adoptRef(*new Record);
        if (key.name == Name::Variable)
            record->offeredAt = 0;
        else
            record->owner = JSThread::currentID(vm);
    }
    return *record;
}

void Checker::hold(VM& vm, Record& holder, JSValue value)
{
    if (!isInHeap(value))
        return;
    Record& record = recordOf(vm, value.asCell());
    if (holder.isPublished())
        record.offeredAt = std::min(record.offeredAt, ++m_now);
    if (record.isPublished() || holder.isPublished() || record.holders.containsIf([&](auto& known) { return known.record.ptr() == &holder; }))
        return;
    constexpr size_t mostHolders = 6;
    if (record.holders.size() == mostHolders)
        record.holders.removeAt(mostHolders / 2);
    record.holders.append({ holder, ++m_now });
}

// For a thread that is not its owner.
void Checker::arrive(Record& record, ThreadID thread)
{
    Time offeredAt = std::min(record.offeredAt, record.formerOwner == thread ? record.takenOverAt : never);
    for (auto& [holder, since] : record.holders)
        offeredAt = std::min(offeredAt, std::max(holder->publishedAt, since));
    if (offeredAt == never && thread == mainThread) {
        // It is taken for a result, unless that thread touches it again.
        record.formerOwner = std::exchange(record.owner, mainThread);
        record.takenOverAt = ++m_now;
        return;
    }
    record.publishedAt = std::min(offeredAt, ++m_now);
    record.holders.clear();
}

void Checker::note(VM& vm, Record& record, JSCell* cell, Access access)
{
    if (!vm.group()->hasThreads())
        return;
    if (!record.isPublished() && record.owner != access.thread)
        arrive(record, access.thread);
    access.time = ++m_now;

    if (record.isPublished()) {
        ASCIILiteral what = cell && cell->isObject() ? cell->classInfo()->className : "variable"_s;
        for (bool isShared : { false, true }) {
            for (const Access& other : record.accesses[isShared]) {
                if (access.effect != Effect::Uses && !(isShared && access.isShared) && other.thread != access.thread && other.time > record.publishedAt && (access.disturbs(other) || other.disturbs(access)))
                    fail(describe(access), " meets ", describe(other), " (", what, ")");
            }
        }
        // Any number of threads can run the same code.
        if (access.writes() && !access.isShared && access.thread != mainThread)
            fail(describe(access), " goes to what another thread has (", what, ")");
        if (cell && (isSlimClosureType(cell->type()) || (cell->type() == CompiledObjectType && !uncheckedDowncast<Object>(cell)->mayBeShared())))
            fail(describe(access), " finds what was laid out for one thread, and another has it (", what, ")");
    }
    if (access.effect == Effect::Uses)
        return;

    constexpr size_t mostAccesses = 16;
    Vector<Access>& kept = record.accesses[access.isShared];
    auto place = std::ranges::find_if(kept, [&](const Access& other) { return other.thread == access.thread && other.effect == access.effect && other.key == access.key; });
    if (place == kept.end() && kept.size() == mostAccesses)
        place = std::ranges::min_element(kept, { }, [](const Access& other) { return other.time; });
    if (place == kept.end())
        kept.append(access);
    else
        *place = access;
}

void Checker::touch(VM& vm, JSCell* cell, Access access)
{
    if (access.effect == Effect::ChangesStorage && mayBeBuiltIn(cell))
        access.effect = Effect::Overwrites;
    Locker locker { m_lock };
    note(vm, recordOf(vm, cell), cell, access);
}

void Checker::check(Instance& instance, SharingEvent event, JSValue subject, JSValue value, uint32_t name)
{
    VM& vm = *instance.vm;
    Access access { Effect::Reads, { event.name, name }, event.isShared, false, JSThread::currentID(vm), lastSite };
    if (event.expectation == SharingEvent::Expectation::NeverRuns)
        fail("code that is taken never to run runs at ", describe(lastSite), " on thread ", access.thread);
    if (event.expectation == SharingEvent::Expectation::RunsOnMainThread && &vm != &vm.rootVM())
        fail("code that is compiled for the main thread runs at ", describe(lastSite), " on thread ", access.thread);

    if (event.name == Name::Variable || event.name == Name::PromotedVariable) {
        Locker locker { m_lock };
        Record& record = recordOfVariable(vm, access.key);
        if (event.kind == Kind::Hold)
            return hold(vm, record, value);
        access.effect = event.kind == Kind::Write ? Effect::Overwrites : Effect::Reads;
        return note(vm, record, nullptr, access);
    }
    if (!isInHeap(subject))
        return;
    JSCell* cell = subject.asCell();
    auto holdValue = [&] {
        Locker locker { m_lock };
        hold(vm, recordOf(vm, cell), value);
    };
    auto touchWith = [&](Effect effect) {
        access.effect = effect;
        touch(vm, cell, access);
    };
    if (event.kind == Kind::Hold) {
        // Anything else may have a setter that keeps it to this thread.
        if (isPlain(cell) || isCompiledCalleeType(cell->type()) || !cell->isObject())
            holdValue();
        return;
    }

    RefPtr<UniquedStringImpl> uid;
    if (event.name == Name::Identifier)
        uid = identifierAt(&instance, name).impl();
    else if (event.name == Name::Computed && value.isSymbol())
        uid = &asSymbol(value)->uid();
    else if (event.name == Name::Computed && value.isString())
        uid = AtomStringImpl::add(asString(value)->tryGetValueWithoutGC()->get());
    if (event.kind == Kind::CallMethod) {
        std::optional<Effect> effect = effectOfMethod(asObject(cell), uid.get());
        access.key = { };
        if (effect)
            touchWith(*effect);
        if (effect && cell->type() != JSWeakSetType && isAnyOf(StringView(uid.get()), { "push"_s, "unshift"_s, "set"_s, "add"_s }))
            holdValue();
        return;
    }
    if (!vm.group()->hasThreads())
        return;
    if (uid && !parseIndex(PropertyName(uid.get())))
        access.key = { Name::Identifier, uid->existingSymbolAwareHash() };
    else if (uid || event.name == Name::Computed)
        access.key = anyElement;
    bool isByte = access.key == anyElement && isTypedArrayType(cell->type());
    auto find = [&](JSObject* object) -> std::optional<bool> {
        PropertySlot slot(object, PropertySlot::InternalMethodType::VMInquiry, &vm);
        if (!uid || access.key == anyElement || !inquire(object, instance.globalObject, uid.get(), slot))
            return std::nullopt;
        return slot.isValue();
    };
    // A locked member of a built-in refuses the change.
    if ((event.kind == Kind::Write || event.kind == Kind::Reshape) && uid && cell->structure()->isImmutablePropertyForReader(uid.get()))
        return touchWith(Effect::Reads);

    switch (event.kind) {
    case Kind::Use:
        return touchWith(Effect::Uses);
    case Kind::Read:
        touchWith(isByte ? Effect::Uses : Effect::Reads);
        access.effect = Effect::Inherits;
        while (uid && isPlain(cell) && isInHeap(subject = asObject(cell)->getPrototypeDirect()) && isPlain(subject.asCell()) && !find(asObject(cell)))
            touch(vm, cell = subject.asCell(), access);
        return;
    case Kind::Write:
        if (isByte)
            return touchWith(Effect::Uses);
        if (event.name == Name::Field || event.name == Name::Private || event.name == Name::Symbol)
            return touchWith(Effect::Overwrites);
        if (uid && access.key != anyElement && isPlain(cell) && !asObject(cell)->isStructureExtensible() && !find(asObject(cell)))
            return touchWith(Effect::Reads);
        if (mayBeBuiltIn(cell) && uid && asObject(cell)->getPrototypeDirect().isObject()) {
            // The accessors of native classes look after themselves.
            JSObject* prototype = asObject(asObject(cell)->getPrototypeDirect());
            if ((prototype->type() == ObjectType || isPlain(prototype)) && find(prototype) == false)
                return touchWith(Effect::Uses);
        }
        return touchWith(isPlain(cell) && cell->type() != ArrayType && find(asObject(cell)) ? Effect::Overwrites : Effect::ChangesStorage);
    case Kind::Reshape:
        return touchWith(Effect::ChangesStorage);
    case Kind::Iterate:
        return touchWith(isIterator(cell) ? Effect::ChangesStorage : Effect::Reads);
    case Kind::Await:
        return touchWith(cell->type() == JSPromiseType ? Effect::ChangesStorage : Effect::Reads);
    case Kind::Run:
    case Kind::Hold:
    case Kind::CallMethod:
        RELEASE_ASSERT_NOT_REACHED();
    }
}

void Checker::willStartThread(VM& vm, const ArgList& values)
{
    Locker locker { m_lock };
    for (size_t index = 0; index < values.size(); ++index) {
        if (!isInHeap(values.at(index)))
            continue;
        Record& record = recordOf(vm, values.at(index).asCell());
        record.offeredAt = std::min(record.offeredAt, ++m_now);
        if (!index && !record.isPublished())
            arrive(record, someOtherThread);
    }
}

void Checker::didMark(VM& vm)
{
    if (&vm != &vm.rootVM())
        return;
    Locker locker { m_lock };
    m_cells.removeIf([&](auto& entry) {
        if (entry.value->rootVM != vm.identifier() || vm.heap.isMarked(entry.key))
            return false;
        entry.value->holders.clear();
        return true;
    });
}

bool Checker::touchNatively(JSCell* cell, Effect effect)
{
    VM* vm = VMGroup::currentVM();
    if (isInCheck || !vm || !vm->group()->hasThreads() || Thread::mayBeGCThread() || vm->heap.worldIsStopped() || vm->heap.mutatorState() != MutatorState::Running || !isInHeap(cell))
        return false;
    SetForScope inCheck(isInCheck, true);
    touch(*vm, cell, { effect, { }, true, true, JSThread::currentID(*vm), lastSite });
    return true;
}

// The lock is also taken for changes that readers do not mind, so it alone is no write.
void Checker::didLock(JSCell* cell)
{
    if (!touchNatively(cell, Effect::Reads))
        return;
    SetForScope inCheck(isInCheck, true);
    if (auto place = std::ranges::find(lockedCells, nullptr, &LockedCell::cell); place != lockedCells.end())
        *place = { cell, extentOf(cell) };
}

void Checker::willUnlock(const void* address)
{
    auto place = std::ranges::find_if(lockedCells.rbegin(), lockedCells.rend(), [&](const LockedCell& locked) { return locked.cell == address; });
    if (isInCheck || place == lockedCells.rend())
        return;
    auto [cell, extent] = std::exchange(*place, { });
    {
        SetForScope inCheck(isInCheck, true);
        if (extentOf(cell) == extent)
            return;
    }
    touchNatively(cell, Effect::ChangesStorage);
}

} // namespace SharingCheckInternal

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTCheckSharing, void, (Instance* instance, EncodedJSValue object, EncodedJSValue value, uint32_t name, uint64_t moduleAndEvent, uint64_t lineAndColumn))
{
    AOT_OPERATION_BEGIN_WITHOUT_COLLECTION(instance, Entry::operationAOTCheckSharing);
    SetForScope inCheck(SharingCheckInternal::isInCheck, true);
    SharingCheckInternal::lastSite = { ModuleID(static_cast<uint32_t>(moduleAndEvent >> 32)), static_cast<uint32_t>(lineAndColumn >> 32), static_cast<uint32_t>(lineAndColumn) };
    SharingCheckInternal::Checker::singleton().check(*instance, std::bit_cast<SharingEvent>(static_cast<uint32_t>(moduleAndEvent)), JSValue::decode(object), JSValue::decode(value), name);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
