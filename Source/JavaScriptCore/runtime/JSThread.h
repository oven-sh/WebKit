/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSObject.h>
#include <JavaScriptCore/ModuleThreads.h>
#include <JavaScriptCore/ThreadScheduler.h>

namespace JSC {

class Exception;
class JSCellButterfly;
class JSWeakMap;
struct ThreadWait;

// What a Thread has only if it is needed, and only until it ends. It is all the event loop that most Threads ever get.
class ThreadMailbox final : public ThreadSafeRefCounted<ThreadMailbox> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ThreadMailbox);
public:
    // From any thread.
    bool wake(ThreadWaiter&);
    void ring();
    // The caller sees to the write barrier of the Thread.
    void addTask(JSCell*);

    // For its own thread.
    void add(ThreadWaiter&);
    // False if there was none.
    bool runTask(VM&);
    enum class Wait : uint8_t { NothingLeft, HasTask, WillUnpark };
    Wait prepareToWait(ThreadParker&);
    // False if it has been rung since the last call.
    bool prepareToWaitForRing(ThreadParker&);
    // False if it has been unparked, or is about to be.
    bool cancelWait();
    void takeTickets();
    // While its thread waits in a way that ring() does not end.
    void setVMToPostTo(VM*);

    void* eventLoop { nullptr };

    // It is destroyed on the Thread's carrier.
    struct Attachment {
        virtual ~Attachment() = default;
    };
    std::unique_ptr<Attachment> nativeCalls;

private:
    friend class AwaitedAnswer;
    friend class JSThread;

    void didGetTask(Locker<Lock>&, VM* waker);

    Lock m_lock;
    ThreadParker* m_sleeper { nullptr };
    VM* m_vmInEventLoop { nullptr };
    bool m_wasRung { false };
    // Each has a reference.
    DoublyLinkedList<ThreadWaiter> m_waiters;
    DoublyLinkedList<ThreadWaiter> m_wokenWaiters;
    // Threads that have failed, promises that others have rejected, and registries that have something to clean up.
    Deque<JSCell*> m_tasks;
    HashSet<Ref<AwaitedAnswer>> m_awaitedAnswers;
    // Under the lock of the JSThread.
    Vector<Ref<ThreadWaiter>, 1> m_joiners;
    RefPtr<AwaitedImports> m_awaitedImports;
};

class JSThread final : public JSNonFinalObject {
public:
    using Base = JSNonFinalObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_EXPORT_INFO;
    DECLARE_VISIT_CHILDREN;

    // The first value is the function.
    inline static JSThread* create(VM&, Structure*, const ArgList& functionAndArguments);
    // Thread.current in a realm that has not started the calling thread. On the main thread that is every realm.
    static JSThread* createStandIn(JSGlobalObject*);
    // The program was compiled for Thread.current to be a stand-in everywhere, and one that takes no properties.
    static bool isCurrentHidden();
    // What Thread.current would be otherwise.
    void setThreadBehind(VM& vm, JSThread* thread) { result().set(vm, this, thread); }
    JSValue threadBehind() { return m_isStandIn && result() ? result().get() : JSValue(this); }
    static uint64_t currentID(VM& vm) { return vm.groupMember()->threadID; }
    // See VMGroupMember::tagForNewThreads. It begins as zero if the program has not started this Thread. On its own thread.
    uint16_t tag() const { return m_tag; }
    void setTag(uint16_t tag) { m_tag = tag; }

    // See ErrorSettings. Also for the main thread.
    static JSCell* errorSettingsOfTurn(VM& vm)
    {
        JSThread* thread = vm.groupMember()->thread;
        if (!thread)
            return vm.groupMember()->errorSettingsOfTurn;
        JSValue value = thread->errorSettings().get();
        // Only this thread sets the flag.
        return value && thread->m_isRunning.load(std::memory_order_relaxed) ? value.asCell() : nullptr;
    }
    static void setErrorSettingsOfTurn(VM& vm, JSCell* first)
    {
        if (JSThread* thread = vm.groupMember()->thread) {
            ASSERT(thread->m_isRunning.load());
            thread->errorSettings().set(vm, thread, first ? JSValue(first) : JSValue());
        } else
            vm.groupMember()->errorSettingsOfTurn = first;
    }

    uint64_t id() const { return m_id; }
    bool isFinished() const { return m_state.load() & isFinishedBit; }
    // That of the module whose evaluation started the thread.
    ModuleClaim::Record* moduleClaim() const { return m_moduleClaim; }
    // The thread whose join() this one is in.
    JSThread* joined() const { return m_isRunning.load(std::memory_order_acquire) ? std::bit_cast<JSThread*>(JSValue::encode(m_values[3].get())) : nullptr; }
    // Its stack keeps the other alive.
    void setJoined(JSThread* thread) { m_values[3].setWithoutWriteBarrier(thread); }

    inline JSValue join(JSGlobalObject*, VM&, ThreadWait&);
    JSPromise* asyncJoin(JSGlobalObject*);

    // On its own thread.
    JSWeakMap* locals(VM&);
    ThreadMailbox* mailbox() const { return m_mailbox.load(std::memory_order_acquire); }
    ThreadMailbox& ensureMailbox();
    RefPtr<AwaitedImports>& awaitedImports() { return ensureMailbox().m_awaitedImports; }
    bool usesEventLoop() const { return m_usesEventLoop; }
    void keepOnVM() { m_staysOnVM = true; }
    void callFunction(VM&);
    enum class Ending : uint8_t { Completed, Terminated, NeverStarted };
    inline void didFinish(VM&, Ending);

    // For a thread that has failed. False if its starter has ended or is the root.
    bool tryLeaveFailureToStarter(VM&);
    // False if somebody has joined it, or handles the rejection.
    bool tryMakeFailureUncaught();
    // The same, without a lock or a change.
    bool isFailureUnhandled();
    bool hasJoiner() const { return m_hasJoiner.load(); }
    JSThread* starter() const { return m_starter.get(); }
    void addJoiner(Ref<ThreadWaiter>&&);
    Exception* uncaughtException(VM&);

private:
    friend class ThreadCarrier;
    friend class UnstartedThreads;

    inline JSThread(VM&, Structure*, uint64_t id);
    static JSCell* createListOfArguments(VM&, const ArgList&);

    friend class AwaitedAnswer;
    ThreadMailbox* mailboxUnlessFinished() WTF_REQUIRES_LOCK(m_lock);
    void closeMailbox(VM&);
    inline JSValue resultOfJoin(JSGlobalObject*, VM&);
    JSValue joinSlow(JSGlobalObject*);
    void didThrow(VM&);
    void keepPromiseForJoiner(VM&, JSPromise*);
    void didReject(VM&, JSValue reason);
    void didFail(VM&, Exception*);
    JSObject* errorOfJoining(JSGlobalObject*, VM&);
    // Empty if the function has returned.
    JSValue thrownValue(JSGlobalObject*, VM&);

    // Until it starts these are the function, the async context, and the arguments or else a list of them.
    static constexpr unsigned numberOfInlineArguments = 3;
    WriteBarrier<Unknown>& result() { return m_values[0]; }
    WriteBarrier<Unknown>& exception() { return m_values[1]; }
    WriteBarrier<Unknown>& mapOfLocals() { return m_values[2]; }
    WriteBarrier<Unknown>& errorSettings() { return m_values[4]; }

    void forgetStarter()
    {
        m_values[1].setUndefined();
        m_starter.clear();
        m_moduleClaim = nullptr;
        m_tag = 0;
    }

    using Values = std::array<EncodedJSValue, 2 + numberOfInlineArguments>;
    inline Values takeValues();
    inline void didReturn(VM&, JSValue);

    // The rest of m_state is the ThreadParker of a joiner.
    static constexpr uintptr_t isFinishedBit = 1;
    static constexpr uintptr_t hasMailboxBit = 2;
    static constexpr uint32_t notQueued = UINT16_MAX;

    const uint64_t m_id;
    std::atomic<uintptr_t> m_state { 0 };
    std::array<WriteBarrier<Unknown>, 2 + numberOfInlineArguments> m_values;
    WriteBarrier<JSThread> m_starter;
    ModuleClaim::Record* m_moduleClaim { nullptr };
    std::atomic<ThreadMailbox*> m_mailbox { nullptr };
    // Hints. The queue has the last word.
    std::atomic<uint32_t> m_positionInQueue { 0 };
    std::atomic<uint16_t> m_indexOfQueue { notQueued };
    uint16_t m_tag { 0 };
    // These two are fixed before the Thread starts.
    uint8_t m_numberOfArguments : 7 { 0 };
    bool m_isStandIn : 1 { false };
    bool m_didThrow { false };
    // Only its carrier uses these three.
    bool m_isOnVMOfJoiner : 1 { false };
    bool m_staysOnVM : 1 { false };
    bool m_usesEventLoop : 1 { false };
    Ending m_ending { Ending::Completed };
    std::atomic<bool> m_isRunning { false };
    std::atomic<bool> m_hasJoiner { false };
    std::atomic<bool> m_hasAsyncJoiner { false };
    Lock m_lock;
};

static_assert(sizeof(JSThread) <= 7 * MarkedBlock::atomSize);

// Throws if the embedder does not let this thread block.
bool checkThreadMayBlock(JSGlobalObject*, ASCIILiteral functionName);

// Resolves the promise so that it settles on this thread, even if the value is a promise that another thread settles.
// didSettle is called first, as soon as the value has settled and on whichever thread that happens. The cell lives until then.
void resolveOnCurrentThread(JSGlobalObject*, JSPromise*, JSValue, JSCell*, Function<void()>&& didSettle = nullptr);

} // namespace JSC
