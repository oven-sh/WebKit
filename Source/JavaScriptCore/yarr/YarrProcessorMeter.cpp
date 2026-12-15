#include "config.h"
#include "YarrProcessorMeter.h"

#include "Options.h"
#include <wtf/CPUTime.h>
#include <wtf/NumberOfCores.h>
#include <wtf/WallTime.h>

#if OS(LINUX)
#include <sched.h>
#include <unistd.h>
#include <wtf/posix/POSIXExtras.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>
#elif OS(DARWIN)
#include <mach/mach.h>
#elif OS(WINDOWS)
#include <windows.h>
#endif

namespace JSC { namespace Yarr {

static constexpr Seconds longestTick = 16_ms;
static constexpr Seconds timeUntilLookIsStale = 250_ms;
static constexpr Seconds longestPause = 30_s;
static std::atomic<MonotonicTime> timeOfNextSpareProcessor;

#if OS(LINUX)

static String beginningOfFile(StringView path)
{
    int file = posixOpen(makeUTF8CString(path), O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return { };
    std::array<Latin1Character, 512> buffer;
    ssize_t length = read(file, buffer.data(), buffer.size());
    close(file);
    return std::span<const Latin1Character> { buffer }.first(std::max<ssize_t>(length, 0));
}

// 0 if there is none.
static uint64_t numberInWord(StringView text, unsigned indexOfWord)
{
    for (auto word : text.split(' ')) {
        if (!indexOfWord--)
            return parseIntegerAllowingTrailingJunk<uint64_t>(word).value_or(0);
    }
    return 0;
}

#endif // OS(LINUX)

bool cpuTimeIsCountedInTicks()
{
#if OS(LINUX)
    static const bool result = !(std::llround(Thread::currentSingleton().cpuTime().nanoseconds()) % 10'000'000);
    return result;
#elif OS(WINDOWS)
    return true;
#else
    return false;
#endif
}

bool isWaitingInSystemCall([[maybe_unused]] Thread& thread)
{
#if OS(LINUX)
    // "4711 (name) S 4710"
    return beginningOfFile(makeString("/proc/self/task/"_s, thread.id(), "/stat"_s)).contains(") S "_s);
#else
    return false;
#endif
}

// With that which a quota has denied.
static std::optional<Seconds> cpuTimeOfGroup()
{
#if OS(LINUX)
    String text = beginningOfFile("/sys/fs/cgroup/cpu.stat"_s);
    if (!text.startsWith("usage_usec "_s))
        return std::nullopt;
    return Seconds::fromMicroseconds(numberInWord(text, 1) + numberInWord(StringView(text).substring(text.find("throttled_usec "_s)), 1));
#elif OS(DARWIN)
    // host_statistics() answers a few calls a second, of all processes together, and repeats itself for the others.
    static const host_t host = mach_host_self();
    natural_t numberOfProcessors;
    processor_info_array_t loads;
    mach_msg_type_number_t count;
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &numberOfProcessors, &loads, &count) != KERN_SUCCESS)
        return std::nullopt;
    double ticks = 0;
    for (auto& load : unsafeMakeSpan(std::bit_cast<processor_cpu_load_info_t>(loads), numberOfProcessors))
        ticks = ticks + load.cpu_ticks[CPU_STATE_USER] + load.cpu_ticks[CPU_STATE_SYSTEM] + load.cpu_ticks[CPU_STATE_NICE];
    vm_deallocate(mach_task_self(), std::bit_cast<vm_address_t>(loads), count * sizeof(*loads));
    return 10_ms * ticks;
#elif OS(WINDOWS)
    FILETIME idleTime, kernelTime, userTime;
    if (!GetSystemTimes(&idleTime, &kernelTime, &userTime))
        return std::nullopt;
    return Seconds::fromNanoseconds(100.0 * (std::bit_cast<uint64_t>(kernelTime) + std::bit_cast<uint64_t>(userTime) - std::bit_cast<uint64_t>(idleTime)));
#else
    return std::nullopt;
#endif
}

Seconds ProcessorMeter::takeCPUTime()
{
    Seconds lastCPUTime = std::exchange(m_cpuTime, CPUTime::forCurrentThread());
    MonotonicTime lastTime = std::exchange(m_time, MonotonicTime::now());
    Seconds cpuTime = m_cpuTime - lastCPUTime;
    Seconds timeAwake = m_time - lastTime - std::exchange(m_timeAsleep, 0_s);

    // If it had to wait for the processor, that was not spare. Or there is a quota that cannot be seen from here, and the other thread waited, too.
    Seconds timeLost = timeAwake - cpuTime;
    if (std::exchange(m_usesSpareProcessor, false) && timeLost > (cpuTimeIsCountedInTicks() ? longestTick : 2_ms))
        timeOfNextSpareProcessor.store(m_time + std::min(longestPause, timeLost / Options::regExpLinearEngineTimeShare()));

    constexpr Seconds longestTurn = 500_us;
    return cpuTimeIsCountedInTicks() ? std::min(timeAwake, longestTurn) : cpuTime;
}

void ProcessorMeter::wait(ThreadCondition& condition, Mutex& mutex, Seconds delay)
{
#if OS(WINDOWS)
    // It is rounded down to milliseconds. A WTF::Condition would spin through the rest.
    delay += 1_ms;
#endif
    MonotonicTime beginning = MonotonicTime::now();
    condition.timedWait(mutex, WallTime::now() + delay);
    constexpr Seconds timeToWakeUp = 20_us;
    m_timeAsleep += MonotonicTime::now() - beginning - timeToWakeUp;
    m_usesSpareProcessor = false;
}

bool ProcessorMeter::hasSpareProcessor()
{
    if (!Options::useRegExpSpareProcessor() || m_time < timeOfNextSpareProcessor.load())
        return false;
    // The thread has to pay for a look that finds none.
    if (Seconds time = m_time - m_timeOfLastLook; time >= m_timeBetweenLooks) {
        m_hasSpareProcessor = findsSpareProcessor();
        m_timeOfLastLook = m_time;
        m_timeBetweenLooks = m_hasSpareProcessor || time >= timeUntilLookIsStale ? 5_ms : std::min(time * 2, timeUntilLookIsStale / 3);
    }
    return m_hasSpareProcessor;
}

bool ProcessorMeter::findsSpareProcessor()
{
    // Two processors are often the halves of one core.
    unsigned numberOfProcessors = WTF::numberOfProcessorCores();
    unsigned numberOfCores = numberOfProcessors / 2;
    double quota = numberOfProcessors;
    if (numberOfProcessors < 2)
        return false;

#if OS(LINUX)
    // "0.52 0.58 0.59 2/1048 4711". Also in a container, these are the threads of the whole machine that want a processor.
    uint64_t numberOfBusyThreads = numberInWord(beginningOfFile("/proc/loadavg"_s), 3);
    if (!numberOfBusyThreads) {
        // A sandbox does not tell.
        timeOfNextSpareProcessor.store(m_time + longestPause);
        return false;
    }
    if (std::max<uint64_t>(numberOfBusyThreads, 2) <= numberOfCores)
        return true;
    static const unsigned numberOfCoresOfMachine = std::max(sysconf(_SC_NPROCESSORS_ONLN), 0l) / 2;
    if (numberOfBusyThreads > numberOfCoresOfMachine)
        return false;

    // If the container has few processors only because of its quota, its threads are spread over all that they may use.
    static const double quotaOfContainer = [] {
        // "250000 100000" or "max 100000"
        String text = beginningOfFile("/sys/fs/cgroup/cpu.max"_s);
        return numberInWord(text, 0) / std::max<double>(numberInWord(text, 1), 1);
    }();
    if (cpu_set_t processors; std::floor(quotaOfContainer) == numberOfProcessors && !sched_getaffinity(0, sizeof(processors), &processors)) {
        numberOfCores = CPU_COUNT(&processors) / 2;
        quota = quotaOfContainer;
    }
#endif
    return numberOfCores >= 2 && hasRoomInGroup(numberOfCores, quota);
}

// By its average since the last look.
bool ProcessorMeter::hasRoomInGroup(unsigned numberOfCores, double quota)
{
    auto& last = m_lastLookAtGroup;
    Seconds time = m_time - last.time;
    if (time < longestTick)
        return last.hasRoom;

    bool hasRoom = false;
    auto cpuTime = cpuTimeOfGroup();
    if (cpuTime && last.cpuTimeOfGroup && time < timeUntilLookIsStale) {
        double all = (*cpuTime - *last.cpuTimeOfGroup) / time;
        double others = all - (m_cpuTime - last.cpuTime) / time;
        // Each of the others can have a thread like this one. Where they exceed the quota together, they run in every other period at most.
        hasRoom = std::round(others) < numberOfCores && all * 1.75 <= quota;
    }
    last = { m_time, m_cpuTime, cpuTime, hasRoom };
    return hasRoom;
}

} } // namespace JSC::Yarr
