/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadHelpers.h"

#include "JSCInlines.h"
#include "JSThread.h"
#include <wtf/NeverDestroyed.h>

#if OS(LINUX)
#include <sys/epoll.h>
#include <unistd.h>
#elif !OS(WINDOWS)
#include <sys/event.h>
#include <unistd.h>
#endif

namespace JSC::ThreadHelpers {

#if OS(WINDOWS)

// Whoever waits for a completion port takes its packets, so only the client can watch one.
bool tryWatch(int, ThreadMailbox&)
{
    return false;
}

bool tryWatch(int, Function<void()>&&)
{
    return false;
}

void stopWatching(int)
{
}

#else // OS(WINDOWS)

#if OS(LINUX)
using Event = epoll_event;
static int createQueue() { return epoll_create1(EPOLL_CLOEXEC); }
static int takeEvents(int queue, std::span<Event> events) { return epoll_wait(queue, events.data(), events.size(), -1); }
static int descriptorOf(const Event& event) { return event.data.fd; }

static bool tryAskForOneEvent(int queue, int descriptor)
{
    Event event { EPOLLIN | EPOLLONESHOT, { .fd = descriptor } };
    return !epoll_ctl(queue, EPOLL_CTL_MOD, descriptor, &event) || !epoll_ctl(queue, EPOLL_CTL_ADD, descriptor, &event);
}
#else
using Event = struct kevent;
static int createQueue() { return kqueue(); }
static int takeEvents(int queue, std::span<Event> events) { return kevent(queue, nullptr, 0, events.data(), events.size(), nullptr); }
static int descriptorOf(const Event& event) { return event.ident; }

static bool tryAskForOneEvent(int queue, int descriptor)
{
    Event event;
    EV_SET(&event, descriptor, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, nullptr);
    return !kevent(queue, &event, 1, nullptr, 0, nullptr);
}
#endif

static constinit Lock s_lockOfWatcher;
static constinit int s_queue = -1;
struct Watcher {
    ThreadMailbox* mailbox { nullptr };
    Function<void()> function;
};
static LazyNeverDestroyed<Vector<Watcher>> s_watcherByDescriptor;

[[noreturn]] static void watch(int queue)
{
    for (std::array<Event, 64> events; ;) {
        int count = takeEvents(queue, events);
        for (int i = 0; i < count; ++i) {
            Locker locker { s_lockOfWatcher };
            Watcher& watcher = s_watcherByDescriptor.get()[descriptorOf(events[i])];
            if (watcher.mailbox)
                watcher.mailbox->ring();
            else if (auto function = std::exchange(watcher.function, nullptr)) {
                locker.unlockEarly();
                function();
            }
        }
    }
}

static bool tryAddWatcher(int descriptor, Watcher&& watcher)
{
    Locker locker { s_lockOfWatcher };
    if (s_queue < 0) {
        int queue = createQueue();
        if (queue < 0)
            return false;
        RefPtr thread = Thread::tryCreate("JS Watcher"_s, [queue] { watch(queue); });
        if (!thread) {
            close(queue);
            return false;
        }
        thread->detach();
        s_watcherByDescriptor.construct();
        s_queue = queue;
    }
    while (s_watcherByDescriptor->size() <= static_cast<size_t>(descriptor))
        s_watcherByDescriptor->append({ });
    s_watcherByDescriptor.get()[descriptor] = WTF::move(watcher);
    locker.unlockEarly();
    return tryAskForOneEvent(s_queue, descriptor);
}

bool tryWatch(int descriptor, ThreadMailbox& mailbox)
{
    return tryAddWatcher(descriptor, { &mailbox, nullptr });
}

bool tryWatch(int descriptor, Function<void()>&& function)
{
    return tryAddWatcher(descriptor, { nullptr, WTF::move(function) });
}

void stopWatching(int descriptor)
{
    Locker locker { s_lockOfWatcher };
    if (s_queue >= 0 && static_cast<size_t>(descriptor) < s_watcherByDescriptor->size())
        s_watcherByDescriptor.get()[descriptor] = { };
}

#endif // OS(WINDOWS)

static thread_local bool s_expectsNextFunctionSoon;

void expectNextFunctionSoon()
{
    s_expectsNextFunctionSoon = true;
}

template<Stack stack>
static bool tryRunInPool(Function<void()>&& function)
{
    static constinit Lock lock;
    static Condition hasWork;
    static size_t numberOfFreeThreads;
    // Of the free ones. They look at the functions again without being woken.
    static size_t numberOfSpinningThreads;
    static std::atomic<unsigned> numberOfRequests;
    Locker locker { lock };
    static NeverDestroyed<Deque<Function<void()>>> functions;
    if (numberOfFreeThreads == functions->size()) {
        auto size = stack == Stack::Small ? StackAllocationSpecification { } : StackAllocationSpecification::RequestSize(roundUpToMultipleOf<MB>(Options::maxPerThreadStackUsage() + 1 * MB));
        RefPtr thread = Thread::tryCreate("JS Blocking"_s, [] {
            Locker locker { lock };
            while (hasWork.waitFor(lock, 5_s, [] { return !functions->isEmpty(); })) {
                {
                    auto function = functions->takeFirst();
                    --numberOfFreeThreads;
                    DropLockForScope dropLock { locker };
                    function();
                }
                ++numberOfFreeThreads;
                if (!std::exchange(s_expectsNextFunctionSoon, false) || !functions->isEmpty())
                    continue;
                ++numberOfSpinningThreads;
                {
                    unsigned seen = numberOfRequests.load();
                    DropLockForScope dropLock { locker };
                    for (auto end = MonotonicTime::now() + longestSpin; numberOfRequests.load() == seen && MonotonicTime::now() < end;)
                        spinLoopPause(1);
                }
                --numberOfSpinningThreads;
            }
            --numberOfFreeThreads;
        }, ThreadType::Unknown, Thread::defaultQOS, Thread::defaultSchedulingPolicy, size);
        if (!thread)
            return false;
        thread->detach();
        ++numberOfFreeThreads;
    }
    functions->append(WTF::move(function));
    bool wakes = functions->size() > numberOfSpinningThreads;
    locker.unlockEarly();
    ++numberOfRequests;
    if (wakes)
        hasWork.notifyOne();
    return true;
}

bool tryRun(Function<void()>&& function, Stack stack)
{
    return stack == Stack::Small ? tryRunInPool<Stack::Small>(WTF::move(function)) : tryRunInPool<Stack::AsOfThread>(WTF::move(function));
}

} // namespace JSC::ThreadHelpers
