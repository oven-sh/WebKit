/*
 * Copyright (C) 2025 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include "JSCJSValue.h"
#include "Microtask.h"
#include "SlotVisitorMacros.h"
#include <wtf/CompactPointerTuple.h>
#include <wtf/Compiler.h>
#include <wtf/Deque.h>
#include <wtf/Ref.h>
#include <wtf/RefCounted.h>
#include <wtf/SentinelLinkedList.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/VectorTraits.h>

namespace JSC {
class JSMicrotaskDispatcher;
}

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

class JSGlobalObject;
class MarkedMicrotaskDeque;
class MicrotaskDispatcher;
class MicrotaskQueue;
class QueuedTask;
class TopExceptionScope;
class VM;

} // namespace JSC

namespace WTF {
// (A task is not a JSValue throughout, so the queue does not share memory with other storage of JSValues.)
template<> struct AllocatorOfElements<JSC::QueuedTask> {
    using Type = MicrotasksMalloc;
};
}

namespace JSC {

class MicrotaskDispatcher : public RefCounted<MicrotaskDispatcher> {
    WTF_MAKE_COMPACT_TZONE_ALLOCATED(MicrotaskDispatcher);
public:
    enum class Type : uint8_t {
        None,
        JSCDebuggable,
        // WebCoreMicrotaskDispatcher starts from here.
        WebCoreUserGestureIndicator,
        WebCoreFunction,
    };

    explicit MicrotaskDispatcher(Type type)
        : m_type(type)
    { }

    virtual ~MicrotaskDispatcher() = default;
    virtual QueuedTaskResult run(QueuedTask&) = 0;
    virtual bool isRunnable() const = 0;
    Type type() const { return m_type; }
    bool isWebCoreMicrotaskDispatcher() const { return static_cast<uint8_t>(m_type) >= static_cast<uint8_t>(Type::WebCoreUserGestureIndicator); }

private:
    Type m_type { Type::None };
};

class DebuggableMicrotaskDispatcher final : public MicrotaskDispatcher {
    WTF_MAKE_COMPACT_TZONE_ALLOCATED(DebuggableMicrotaskDispatcher);
public:
    explicit DebuggableMicrotaskDispatcher()
        : MicrotaskDispatcher(Type::JSCDebuggable)
    { }

    static Ref<DebuggableMicrotaskDispatcher> create()
    {
        return adoptRef(*new DebuggableMicrotaskDispatcher());
    }

    QueuedTaskResult run(QueuedTask&) final;
    bool isRunnable() const final;
};

class QueuedTask {
    WTF_MAKE_TZONE_ALLOCATED(QueuedTask);
    friend class MicrotaskQueue;
    friend class MarkedMicrotaskDeque;
public:
    static constexpr unsigned maxArguments = maxMicrotaskArguments;
    using Result = QueuedTaskResult;

    QueuedTask(JSMicrotaskDispatcher* dispatcher)
        : m_dispatcher(std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(dispatcher) | isJSMicrotaskDispatcherFlag), static_cast<uint16_t>(InternalMicrotask::Opaque))
    {
    }

    template<typename... Args>
    requires (sizeof...(Args) <= maxArguments) && (std::is_convertible_v<Args, JSValue> && ...)
    QueuedTask(JSMicrotaskDispatcher* dispatcher, InternalMicrotask job, uint8_t payload, JSGlobalObject* globalObject, Args&&...args)
        : m_dispatcher(
            dispatcher ? std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(dispatcher) | isJSMicrotaskDispatcherFlag) : std::bit_cast<JSCell*>(globalObject),
            static_cast<uint16_t>(job) | (static_cast<uint16_t>(payload) << 8))
        , m_arguments { std::forward<Args>(args)... }
    {
    }

    void setDispatcher(JSMicrotaskDispatcher* dispatcher)
    {
        m_dispatcher.setPointer(std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(dispatcher) | isJSMicrotaskDispatcherFlag));
    }

    bool isRunnable() const;

    // Defined in MicrotaskQueueInlines.h (requires JSType knowledge).
    JSCell* dispatcher() const;
    JSGlobalObject* globalObject() const;
    JSMicrotaskDispatcher* jsMicrotaskDispatcher() const;
    std::optional<MicrotaskIdentifier> identifier() const;
    InternalMicrotask job() const { return static_cast<InternalMicrotask>(static_cast<uint8_t>(m_dispatcher.type())); }
    // Task-specific metadata stored in upper 8 bits of type field.
    // Typically holds JSPromise::Status or a nested InternalMicrotask value.
    uint8_t payload() const { return static_cast<uint8_t>(m_dispatcher.type() >> 8); }
    std::span<const JSValue, maxArguments> arguments() const { return std::span<const JSValue, maxArguments> { m_arguments, maxArguments }; }

#if USE(BUN_JSC_ADDITIONS)
    static constexpr ptrdiff_t offsetOfDispatcher() { return OBJECT_OFFSETOF(QueuedTask, m_dispatcher); }
    static constexpr ptrdiff_t offsetOfArguments() { return OBJECT_OFFSETOF(QueuedTask, m_arguments); }
#endif

private:
    bool isJSMicrotaskDispatcher() const
    {
        return std::bit_cast<uintptr_t>(m_dispatcher.pointer()) & isJSMicrotaskDispatcherFlag;
    }

    static constexpr uintptr_t isJSMicrotaskDispatcherFlag = 0x1;
    CompactPointerTuple<JSCell*, uint16_t> m_dispatcher;
    JSValue m_arguments[maxArguments] { };
};
#if USE(BUN_JSC_ADDITIONS)
static_assert(sizeof(QueuedTask) <= 48, "Size of QueuedTask is critical for performance");
#else
static_assert(sizeof(QueuedTask) <= 32, "Size of QueuedTask is critical for performance");
#endif
static_assert(std::is_trivially_destructible_v<QueuedTask>);

class MarkedMicrotaskDeque {
public:
    friend class MicrotaskQueue;

    MarkedMicrotaskDeque() = default;

    const QueuedTask& front() const LIFETIME_BOUND { return m_queue.first(); }

    QueuedTask dequeue()
    {
        if (m_markedBefore)
            --m_markedBefore;
        return m_queue.takeFirst();
    }

    void enqueue(QueuedTask&& task)
    {
        m_queue.append(WTF::move(task));
    }

    bool canEnqueueWithoutExpanding() const { return m_queue.canAppendWithoutExpanding(); }

    void enqueueWithoutExpanding(QueuedTask&& task)
    {
        m_queue.uncheckedAppend(WTF::move(task));
    }

    bool isEmpty() const
    {
        return m_queue.isEmpty();
    }

    size_t size() const { return m_queue.size(); }

#if ENABLE(AOT)
    bool allOf(NOESCAPE const Invocable<bool(const QueuedTask&)> auto& functor) const
    {
        for (const QueuedTask& task : m_queue) {
            if (!functor(task))
                return false;
        }
        return true;
    }

    bool endsWith(InternalMicrotask job, JSValue argument) const { return !m_queue.isEmpty() && m_queue.last().job() == job && m_queue.last().m_arguments[0] == argument; }

    // Keeps their order and appends them to the other queue.
    void moveTasksAfter(size_t count, MarkedMicrotaskDeque& other)
    {
        Vector<QueuedTask, 8> moved;
        while (m_queue.size() > count)
            moved.append(m_queue.takeLast());
        while (!moved.isEmpty())
            other.m_queue.append(moved.takeLast());
        m_markedBefore = std::min(m_markedBefore, m_queue.size());
    }
#endif

    void clear()
    {
        m_queue.clear();
        m_markedBefore = 0;
    }

#if USE(BUN_JSC_ADDITIONS)
    // Defined in MicrotaskQueueInlines.h (requires globalObject() from QueuedTask).
    inline void clearForGlobalObject(JSGlobalObject* targetGlobalObject);

    // Re-insert at the front. Everything already in the deque shifts by one, so the
    // "already marked" prefix can no longer be trusted; rescan from the start.
    void prepend(QueuedTask&& task)
    {
        m_queue.prepend(WTF::move(task));
        m_markedBefore = 0;
    }

    QueuedTask takeLast()
    {
        QueuedTask task = m_queue.takeLast();
        if (m_markedBefore > m_queue.size())
            m_markedBefore = m_queue.size();
        return task;
    }
#endif

    void beginMarking()
    {
        m_markedBefore = 0;
    }

    void swap(MarkedMicrotaskDeque& other)
    {
        m_queue.swap(other.m_queue);
        std::swap(m_markedBefore, other.m_markedBefore);
    }

    JS_EXPORT_PRIVATE bool hasMicrotasksForFullyActiveDocument() const;

    DECLARE_VISIT_AGGREGATE;

#if USE(BUN_JSC_ADDITIONS)
    static constexpr ptrdiff_t offsetOfStart() { return OBJECT_OFFSETOF(MarkedMicrotaskDeque, m_queue) + Deque<QueuedTask>::offsetOfStart(); }
    static constexpr ptrdiff_t offsetOfEnd() { return OBJECT_OFFSETOF(MarkedMicrotaskDeque, m_queue) + Deque<QueuedTask>::offsetOfEnd(); }
    static constexpr ptrdiff_t offsetOfCapacityMask() { return OBJECT_OFFSETOF(MarkedMicrotaskDeque, m_queue) + Deque<QueuedTask>::offsetOfCapacityMask(); }
    static constexpr ptrdiff_t offsetOfBuffer() { return OBJECT_OFFSETOF(MarkedMicrotaskDeque, m_queue) + Deque<QueuedTask>::offsetOfBuffer(); }
    static constexpr ptrdiff_t offsetOfMarkedBefore() { return OBJECT_OFFSETOF(MarkedMicrotaskDeque, m_markedBefore); }
#endif

private:
    Deque<QueuedTask> m_queue;
    size_t m_markedBefore { 0 };
};

class MicrotaskQueue : public BasicRawSentinelNode<MicrotaskQueue>, public RefCounted<MicrotaskQueue> {
    WTF_MAKE_TZONE_ALLOCATED_EXPORT(MicrotaskQueue, JS_EXPORT_PRIVATE);
    WTF_MAKE_NONCOPYABLE(MicrotaskQueue);
public:
    JS_EXPORT_PRIVATE static Ref<MicrotaskQueue> create(VM&);
    JS_EXPORT_PRIVATE virtual ~MicrotaskQueue();

    inline void enqueue(QueuedTask&&);
    JS_EXPORT_PRIVATE void enqueueSlow(QueuedTask&&);

    bool canEnqueueWithoutSlowPath() const { return m_isScheduledToRun && m_queue.canEnqueueWithoutExpanding(); }
    void enqueueFast(QueuedTask&& task)
    {
        ASSERT(canEnqueueWithoutSlowPath());
        ASSERT(!task.isJSMicrotaskDispatcher());
        m_queue.enqueueWithoutExpanding(WTF::move(task));
    }

    bool isEmpty() const
    {
        return m_queue.isEmpty();
    }

    size_t size() const { return m_queue.size(); }

#if ENABLE(AOT)
    bool allOf(NOESCAPE const Invocable<bool(const QueuedTask&)> auto& functor) const { return m_queue.allOf(functor); }
    bool endsWith(InternalMicrotask job, JSValue argument) const { return m_queue.endsWith(job, argument); }

    void moveTasksAfter(size_t count, MicrotaskQueue& other)
    {
        m_queue.moveTasksAfter(count, other.m_queue);
        if (!other.m_isScheduledToRun && !other.isEmpty())
            other.scheduleToRunIfNeeded();
    }
#endif

    void clear()
    {
        m_queue.clear();
        m_toKeep.clear();
#if USE(BUN_JSC_ADDITIONS)
        for (auto& scope : m_drainScopes)
            scope->deferred.clear();
#endif
    }

#if USE(BUN_JSC_ADDITIONS)
    // Defined in MicrotaskQueueInlines.h (requires MarkedMicrotaskDeque::clearForGlobalObject).
    inline void clearForGlobalObject(JSGlobalObject* targetGlobalObject);

    // Drain scopes.
    //
    // The embedder can turn its event loop from inside a synchronous frame while
    // admitting only work that frame causes. beginDrainScope() sets aside every task
    // already queued — they belong to the code the frame interrupted — so that until
    // endDrainScope() a checkpoint runs only what has been queued since (by the scope's
    // own code, transitively). endDrainScope() puts the set-aside tasks back at the
    // front of the queue in their original order. Scopes nest: an inner scope sets
    // aside the outer scope's pending tasks the same way. While any scope is open,
    // VM::drainMicrotasks() is not the end of the outer frame's job, so it skips
    // unhandled-rejection notification and WeakRef finalization.
    //
    // `admitLoaderJobs`: module-loader pipeline jobs already queued are keyed by loader
    // state the scope shares with the outer program (a scope awaiting an `import()` of
    // a module whose fetch has already settled depends on them), so a scope that may
    // import keeps them in the queue. See isDrainScopeLoaderJob.
    struct DrainScope {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(DrainScope);
        MarkedMicrotaskDeque deferred;
    };
    bool hasOpenDrainScope() const { return !m_drainScopes.isEmpty(); }
    JS_EXPORT_PRIVATE void beginDrainScope(bool admitLoaderJobs);
    JS_EXPORT_PRIVATE void endDrainScope();
#endif

    void beginMarking()
    {
        m_queue.beginMarking();
        m_toKeep.beginMarking();
#if USE(BUN_JSC_ADDITIONS)
        for (auto& scope : m_drainScopes)
            scope->deferred.beginMarking();
#endif
    }

    DECLARE_VISIT_AGGREGATE;

    template<bool useCallOnEachMicrotask>
    inline void performMicrotaskCheckpoint(VM&, NOESCAPE const Invocable<void(JSGlobalObject*, JSGlobalObject*)> auto& globalObjectSwitchCallback);

    bool hasMicrotasksForFullyActiveDocument() const
    {
        return m_queue.hasMicrotasksForFullyActiveDocument();
    }

    bool isScheduledToRun() const { return m_isScheduledToRun; }
    void setIsScheduledToRun(bool value) { m_isScheduledToRun = value; }

    bool isPerformingMicrotaskCheckpoint() const { return m_isPerformingMicrotaskCheckpoint; }

#if USE(BUN_JSC_ADDITIONS)
    static constexpr ptrdiff_t offsetOfStart() { return OBJECT_OFFSETOF(MicrotaskQueue, m_queue) + MarkedMicrotaskDeque::offsetOfStart(); }
    static constexpr ptrdiff_t offsetOfEnd() { return OBJECT_OFFSETOF(MicrotaskQueue, m_queue) + MarkedMicrotaskDeque::offsetOfEnd(); }
    static constexpr ptrdiff_t offsetOfCapacityMask() { return OBJECT_OFFSETOF(MicrotaskQueue, m_queue) + MarkedMicrotaskDeque::offsetOfCapacityMask(); }
    static constexpr ptrdiff_t offsetOfBuffer() { return OBJECT_OFFSETOF(MicrotaskQueue, m_queue) + MarkedMicrotaskDeque::offsetOfBuffer(); }
    static constexpr ptrdiff_t offsetOfMarkedBefore() { return OBJECT_OFFSETOF(MicrotaskQueue, m_queue) + MarkedMicrotaskDeque::offsetOfMarkedBefore(); }
    static constexpr ptrdiff_t offsetOfIsScheduledToRun() { return OBJECT_OFFSETOF(MicrotaskQueue, m_isScheduledToRun); }
#endif

protected:
    JS_EXPORT_PRIVATE MicrotaskQueue(VM&);
    virtual void scheduleToRunIfNeeded()
    {
        setIsScheduledToRun(true);
    }
    bool m_isScheduledToRun { false };
    bool m_isPerformingMicrotaskCheckpoint { false };

private:
    JS_EXPORT_PRIVATE std::pair<JSGlobalObject*, bool> drainWithUseCallOnEachMicrotask(JSGlobalObject* currentGlobalObject, VM&, TopExceptionScope&);
    JS_EXPORT_PRIVATE std::pair<JSGlobalObject*, bool> drainWithoutUseCallOnEachMicrotask(JSGlobalObject* currentGlobalObject, VM&, TopExceptionScope&);

    template<bool useCallOnEachMicrotask>
    ALWAYS_INLINE std::pair<JSGlobalObject*, bool> drain(JSGlobalObject* globalObject, VM& vm, TopExceptionScope& scope)
    {
        if constexpr (useCallOnEachMicrotask)
            return drainWithUseCallOnEachMicrotask(globalObject, vm, scope);
        else
            return drainWithoutUseCallOnEachMicrotask(globalObject, vm, scope);
    }

    template<bool useCallOnEachMicrotask>
    std::pair<JSGlobalObject*, bool> drainImpl(JSGlobalObject*, VM&, TopExceptionScope&);

    MarkedMicrotaskDeque m_queue;
    MarkedMicrotaskDeque m_toKeep;
#if USE(BUN_JSC_ADDITIONS)
    Vector<std::unique_ptr<DrainScope>, 2> m_drainScopes; // innermost last
#endif
};

JS_EXPORT_PRIVATE void runMicrotaskWithDebugger(JSGlobalObject*, VM&, QueuedTask&);

} // namespace JSC
namespace WTF {

template<> struct VectorTraits<JSC::QueuedTask> : VectorTraitsBase<true, JSC::QueuedTask> {
    static constexpr bool canCompareWithMemcmp = false;
};

} // namespace WTF

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
