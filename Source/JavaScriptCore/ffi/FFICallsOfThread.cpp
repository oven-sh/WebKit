/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "FFICallsOfThread.h"

#if ENABLE(FFI)

#include "FrameTracers.h"
#include "JSCInlines.h"
#include "ThreadCarrier.h"
#include "ThreadHelpers.h"
#include <wtf/NumberOfCores.h>
#include <wtf/threads/BinarySemaphore.h>

namespace JSC::FFI {

static constinit thread_local Helper* s_currentHelper;

// The Thread and its native thread take turns. While one waits for its call to return, it makes those that the other asks for.
class Helper final : public ThreadSafeRefCounted<Helper> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Helper);
public:
    enum Side : uint8_t { OfThread, OfHelper };

    static RefPtr<Helper> tryCreate(VM& vm)
    {
        if (s_count.load() >= Options::maxJSThreads())
            return nullptr;
        Ref helper = adoptRef(*new Helper(vm));
        bool didStart = ThreadHelpers::tryRun([helper] {
            SetForScope current { s_currentHelper, helper.ptr() };
            helper->serve(OfHelper);
        }, ThreadHelpers::Stack::AsOfThread);
        return didStart ? helper.ptr() : nullptr;
    }

    ~Helper() { --s_count; }

    void call(Side side, const ScopedLambda<void()>& function, WhileBlocked whileBlocked = WhileBlocked::ChangeAnything)
    {
        endTurn(side, &function);
        serve(side, whileBlocked);
    }

    void dismiss() { endTurn(OfThread, nullptr); }

private:
    explicit Helper(VM& vm)
        : m_vm(vm)
    {
        ++s_count;
    }

    void serve(Side side, WhileBlocked whileBlocked = WhileBlocked::ChangeAnything)
    {
        for (waitForTurn(side, whileBlocked); m_request; waitForTurn(side, whileBlocked)) {
            (*m_request)();
            endTurn(side, nullptr);
        }
    }

    void endTurn(Side side, const ScopedLambda<void()>* request)
    {
        m_request = request;
        if (!(m_turn.exchange(!side) & otherSleepsBit))
            return;
        if (side == OfThread || !m_parker)
            m_semaphores[!side].signal();
        else
            m_vm.group()->scheduler().unparkFromHelper(*m_parker);
    }

    void waitForTurn(Side side, WhileBlocked whileBlocked)
    {
        // Longer than it takes to wake the other side, or each would always find the other asleep.
        Seconds timeToSpin = WTF::numberOfProcessorCores() > 1 ? 50_us : 0_us;
        uint8_t turnOfOther = !side;
        for (auto end = MonotonicTime::now() + timeToSpin; m_turn.load() == turnOfOther && MonotonicTime::now() < end;) { }
        if (side == OfThread)
            m_parker = whileBlocked == WhileBlocked::ChangeAnything ? &ThreadParker::current(m_vm) : nullptr;
        if (!m_turn.compare_exchange_strong(turnOfOther, turnOfOther | otherSleepsBit))
            return;
        if (side == OfHelper)
            return m_semaphores[side].wait();
        if (!m_parker)
            return BlockingScope::run(whileBlocked, [&] { m_semaphores[side].wait(); });
        ThreadCarrier& carrier = ThreadCarrier::of(m_vm);
        // A callback has thrown it, and the native function goes on.
        SuspendExceptionScope suspendException { m_vm };
        ++carrier.numberOfOpenWaits;
        carrier.waitForUnpark();
        --carrier.numberOfOpenWaits;
    }

    static inline constinit std::atomic<unsigned> s_count;
    static constexpr uint8_t otherSleepsBit = 2;

    VM& m_vm;
    std::atomic<uint8_t> m_turn { OfThread };
    // Null says that the innermost call has returned.
    const ScopedLambda<void()>* m_request { nullptr };
    ThreadParker* m_parker { nullptr };
    std::array<BinarySemaphore, 2> m_semaphores;
};

CallsOfThread* CallsOfThread::current()
{
    VM* vm = VMGroup::currentVM();
    JSThread* thread = vm ? vm->groupMember()->thread : nullptr;
    if (!thread)
        return nullptr;
    if (ThreadMailbox* mailbox = thread->mailbox(); mailbox && mailbox->nativeCalls) [[likely]]
        return static_cast<CallsOfThread*>(mailbox->nativeCalls.get());
    auto& calls = thread->ensureMailbox().nativeCalls;
    calls = makeUnique<CallsOfThread>(*vm);
    return static_cast<CallsOfThread*>(calls.get());
}

CallsOfThread::CallsOfThread(VM& vm)
    : m_vm(vm)
    , m_hasReservedCarrier(ThreadCarrier::of(vm).tryReserve())
{
    ThreadScheduler::keepCurrentThreadOnVM(vm);
}

CallsOfThread::~CallsOfThread()
{
    if (m_helper)
        m_helper->dismiss();
    if (m_hasReservedCarrier)
        ThreadCarrier::of(m_vm).endReservation();
}

void CallsOfThread::pruneReturnedCStrings()
{
    m_returnedCStrings.removeIf([](auto& entry) { return entry.key->hasEnded(); });
    // By then it has taken longer to make the new ones than it will to look at all of them.
    m_costToPruneAt = std::max(minimumCostToPruneAt, m_returnedCStrings.size() * costOfEntry);
    m_costSincePruning = 0;
}

bool CallsOfThread::tryCallOnHelper(WhileBlocked whileBlocked, const ScopedLambda<void()>& function)
{
    if (!m_helper && (m_hasReservedCarrier || !(m_helper = Helper::tryCreate(m_vm))))
        return false;
    ThreadCarrier::PinScope pin { m_vm };
    m_helper->call(Helper::OfThread, function, whileBlocked);
    m_vm.didSynchronizeWithOtherThreads();
    return true;
}

bool CallsOfThread::isOnHelper()
{
    return s_currentHelper;
}

void CallsOfThread::callBackOnThread(const ScopedLambda<void()>& function)
{
    s_currentHelper->call(Helper::OfHelper, function);
}

} // namespace JSC::FFI

#endif // ENABLE(FFI)
