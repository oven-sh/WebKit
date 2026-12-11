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
static LazyNeverDestroyed<Vector<ThreadMailbox*>> s_mailboxByDescriptor;

[[noreturn]] static void watch(int queue)
{
    for (std::array<Event, 64> events; ;) {
        int count = takeEvents(queue, events);
        for (int i = 0; i < count; ++i) {
            Locker locker { s_lockOfWatcher };
            if (ThreadMailbox* mailbox = s_mailboxByDescriptor.get()[descriptorOf(events[i])])
                mailbox->ring();
        }
    }
}

bool tryWatch(int descriptor, ThreadMailbox& mailbox)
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
        s_mailboxByDescriptor.construct();
        s_queue = queue;
    }
    while (s_mailboxByDescriptor->size() <= static_cast<size_t>(descriptor))
        s_mailboxByDescriptor->append(nullptr);
    s_mailboxByDescriptor.get()[descriptor] = &mailbox;
    locker.unlockEarly();
    return tryAskForOneEvent(s_queue, descriptor);
}

void stopWatching(int descriptor)
{
    Locker locker { s_lockOfWatcher };
    if (s_queue >= 0 && static_cast<size_t>(descriptor) < s_mailboxByDescriptor->size())
        s_mailboxByDescriptor.get()[descriptor] = nullptr;
}

#endif // OS(WINDOWS)

bool tryRun(Function<void()>&& function)
{
    static constinit Lock lock;
    static Condition hasWork;
    static size_t numberOfFreeThreads;
    Locker locker { lock };
    static NeverDestroyed<Deque<Function<void()>>> functions;
    if (numberOfFreeThreads == functions->size()) {
        RefPtr thread = Thread::tryCreate("JS Blocking"_s, [] {
            Locker locker { lock };
            for (; hasWork.waitFor(lock, 5_s, [] { return !functions->isEmpty(); }); ++numberOfFreeThreads) {
                auto function = functions->takeFirst();
                --numberOfFreeThreads;
                DropLockForScope dropLock { locker };
                function();
            }
            --numberOfFreeThreads;
        });
        if (!thread)
            return false;
        thread->detach();
        ++numberOfFreeThreads;
    }
    functions->append(WTF::move(function));
    hasWork.notifyOne();
    return true;
}

} // namespace JSC::ThreadHelpers
