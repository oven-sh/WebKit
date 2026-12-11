/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadHelpers.h"

#include "JSCInlines.h"
#include "JSThread.h"
#include <sys/epoll.h>
#include <wtf/NeverDestroyed.h>

namespace JSC::ThreadHelpers {

static constinit Lock s_lockOfWatcher;
static constinit int s_epoll = -1;
struct Watcher {
    ThreadMailbox* mailbox { nullptr };
    Function<void()> function;
};
static LazyNeverDestroyed<Vector<Watcher>> s_watcherByDescriptor;

[[noreturn]] static void watch(int epoll)
{
    for (std::array<epoll_event, 64> events; ;) {
        int count = epoll_wait(epoll, events.data(), events.size(), -1);
        for (int i = 0; i < count; ++i) {
            Locker locker { s_lockOfWatcher };
            Watcher& watcher = s_watcherByDescriptor.get()[events[i].data.fd];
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
    if (s_epoll < 0) {
        int epoll = epoll_create1(EPOLL_CLOEXEC);
        if (epoll < 0)
            return false;
        RefPtr thread = Thread::tryCreate("JS Watcher"_s, [epoll] { watch(epoll); });
        if (!thread) {
            close(epoll);
            return false;
        }
        thread->detach();
        s_watcherByDescriptor.construct();
        s_epoll = epoll;
    }
    while (s_watcherByDescriptor->size() <= static_cast<size_t>(descriptor))
        s_watcherByDescriptor->append({ });
    s_watcherByDescriptor.get()[descriptor] = WTF::move(watcher);
    locker.unlockEarly();
    epoll_event event { EPOLLIN | EPOLLONESHOT, { .fd = descriptor } };
    return !epoll_ctl(s_epoll, EPOLL_CTL_MOD, descriptor, &event) || !epoll_ctl(s_epoll, EPOLL_CTL_ADD, descriptor, &event);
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
    if (s_epoll >= 0 && static_cast<size_t>(descriptor) < s_watcherByDescriptor->size())
        s_watcherByDescriptor.get()[descriptor] = { };
}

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
