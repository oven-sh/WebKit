#pragma once

#include <wtf/MonotonicTime.h>
#include <wtf/Threading.h>

namespace JSC { namespace Yarr {

// Windows and gVisor charge a whole tick of 10 to 16 ms to the thread that it finds running.
bool cpuTimeIsCountedInTicks();
// False if the system does not tell.
bool isWaitingInSystemCall(Thread&);

// For a thread that works in turns of well under a millisecond, next to a busy one that it must not slow down.
class ProcessorMeter {
public:
    // Of the current thread, since the last call.
    Seconds takeCPUTime();
    // At the time of that call. When in doubt, it is false.
    bool hasSpareProcessor();
    // For one turn.
    bool tryUseSpareProcessor() { return m_usesSpareProcessor = hasSpareProcessor(); }
    // It can end early.
    void wait(ThreadCondition&, Mutex&, Seconds);

private:
    bool findsSpareProcessor();
    bool hasRoomInGroup(unsigned numberOfCores, double quota);

    MonotonicTime m_time;
    Seconds m_cpuTime;
    Seconds m_timeAsleep;

    MonotonicTime m_timeOfLastLook;
    Seconds m_timeBetweenLooks;
    bool m_hasSpareProcessor { false };
    bool m_usesSpareProcessor { false };

    // The group is the container, or else the machine.
    struct {
        MonotonicTime time;
        Seconds cpuTime;
        std::optional<Seconds> cpuTimeOfGroup;
        bool hasRoom { false };
    } m_lastLookAtGroup;
};

} } // namespace JSC::Yarr
