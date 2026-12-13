#include "config.h"
#include "Py.h"

#include <time.h>

namespace JSC::Py {

constexpr Nanoseconds second = 1'000'000'000;
static double roundTime(double value, Round mode) { return mode == Round::HalfEven ? std::nearbyint(value) : mode == Round::Ceiling || (mode == Round::Up && value >= 0) ? std::ceil(value) : std::floor(value); }
static std::optional<int64_t> checkedInt64(double value, const char* message) { return value >= -0x1p63 && value < 0x1p63 ? std::optional<int64_t>(value) : overflowError(message); }
static std::optional<double> toNumber(JSValue value)
{
    double number = TRY(toDouble(value));
    return std::isnan(number) ? valueError("Invalid value NaN (not a number)") : std::optional(number);
}
static std::optional<int64_t> scale(JSValue value, Round mode, int64_t unit, const char* message)
{
    if (!hasIndex(value))
        return checkedInt64(roundTime(TRY(toNumber(value)) * unit, mode), message);
    int overflow;
    int64_t result = TRY(toInt64(value, overflow));
    return overflow || __builtin_mul_overflow(result, unit, &result) ? overflowError(message) : std::optional(result);
}
std::optional<Nanoseconds> timeFromSeconds(JSValue value, Round mode) { return scale(value, mode, second, "timestamp out of range for C PyTime_t"); }
std::optional<Nanoseconds> timeFromMilliseconds(JSValue value, Round mode) { return scale(value, mode, second / 1000, "timestamp out of range for C PyTime_t"); }
std::optional<int64_t> toTimeT(JSValue value, Round mode) { return scale(value, mode, 1, "timestamp out of range for platform time_t"); }

std::optional<std::pair<int64_t, long>> splitTime(JSValue value, long denominator, Round mode)
{
    if (hasIndex(value))
        return std::pair { TRY(toTimeT(value)), 0L };
    double whole;
    double fraction = roundTime(std::modf(TRY(toNumber(value)), &whole) * denominator, mode);
    int carry = (fraction >= denominator) - (fraction < 0);
    return std::pair { TRY(checkedInt64(whole + carry, "timestamp out of range for platform time_t")), static_cast<long>(fraction) - carry * denominator };
}

int64_t divideTime(Nanoseconds time, int64_t unit, Round mode)
{
    int64_t quotient = time / unit;
    int64_t rest = std::abs(time % unit);
    bool awayFromZero = mode == Round::HalfEven ? rest > unit / 2 || (rest == unit / 2 && (quotient & 1)) : rest && (mode == Round::Up || (mode == Round::Ceiling) == (time >= 0));
    return quotient + (time < 0 ? -awayFromZero : awayFromZero);
}

double timeToSeconds(Nanoseconds time) { return time % second ? time / 1e9 : static_cast<double>(time / second); }
static Nanoseconds readClock(clockid_t clock)
{
    timespec time;
    clock_gettime(clock, &time);
    return time.tv_sec * second + time.tv_nsec;
}
#if OS(DARWIN)
constexpr clockid_t monotonicClock = CLOCK_UPTIME_RAW;
#else
constexpr clockid_t monotonicClock = CLOCK_MONOTONIC;
#endif
Nanoseconds monotonicTime() { return readClock(monotonicClock); }
Nanoseconds wallTime() { return std::abs(global()->overridenDateNow) < 9e12 ? static_cast<Nanoseconds>(global()->overridenDateNow) * 1'000'000 : readClock(CLOCK_REALTIME); }

PY_STRUCT(struct_time, "time.struct_time", tm_year, tm_mon, tm_mday, tm_hour, tm_min, tm_sec, tm_wday, tm_yday, tm_isdst, tm_zone, tm_gmtoff)

static std::optional<tm> breakDown(const char* name, const Args& args, tm* (*function)(const time_t*, tm*) = localtime_r)
{
    TRY(checkParseTuple(name, args, 0, 1));
    time_t when = unlessNone(args.get(0)) ? TRY(toTimeT(args[0])) : divideTime(wallTime(), second, Round::Floor);
    tm result;
    errno = EINVAL;
    return function(&when, &result) ? std::optional(result) : osError();
}
static JSValue structTime(const tm& t)
{
    return newStructSequence(TYPE(struct_time), { pyInt(t.tm_year + 1900LL), pyInt(t.tm_mon + 1), pyInt(t.tm_mday), pyInt(t.tm_hour), pyInt(t.tm_min), pyInt(t.tm_sec), pyInt((t.tm_wday + 6) % 7), pyInt(t.tm_yday + 1),
        pyInt(t.tm_isdst), decodeLocale(t.tm_zone), pyInt(t.tm_gmtoff) });
}

static std::optional<tm> fromTuple(JSValue value, const char* name, bool isChecked = true)
{
    if (!value)
        return breakDown(name, { });
    if (!isTuple(value) || asTuple(value)->size() != 9)
        return typeError(isTuple(value) ? "%s(): illegal time tuple argument" : "Tuple or struct_time argument required", name);
    tm t { };
    TRY(parseTuple(name, asTuple(value)->span(), 9, t.tm_year, t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, t.tm_wday, t.tm_yday, t.tm_isdst));
    if (__builtin_sub_overflow(t.tm_year, 1900, &t.tm_year))
        return overflowError("year out of range");
    t.tm_mon -= !isChecked || t.tm_mon;
    t.tm_yday -= !isChecked || t.tm_yday;
    t.tm_mday += isChecked && !t.tm_mday;
    t.tm_wday = static_cast<int>(t.tm_wday + 1U) % 7;
    if (isExactly(value, TYPE(struct_time))) {
        if (JSValue zone = unlessNone(asTuple(value)->at(9)))
            t.tm_zone = const_cast<char*>(TRY(isStr(zone) ? encodeUTF8(zone) : typeError("bad argument type for built-in operation"))->chars());
        t.tm_gmtoff = TRY(toInt64(unlessNone(asTuple(value)->at(10)) ?: pyInt(0)));
    }
    for (auto [field, limit, what] : { std::tuple { t.tm_mon, 12, "month" }, { t.tm_mday, 32, "day of month" }, { t.tm_hour, 24, "hour" }, { t.tm_min, 60, "minute" }, { t.tm_sec, 62, "seconds" },
        { t.tm_wday, 7, "day of week" }, { t.tm_yday, 366, "day of year" } })
        TRY(!isChecked || isValidIndex(field, limit) || valueError("%s out of range", what));
    return t;
}
static JSValue asText(const tm& t)
{
    return format("%.3s %.3s%3d %.2d:%.2d:%.2d %d", &"SunMonTueWedThuFriSat"[t.tm_wday * 3], &"JanFebMarAprMayJunJulAugSepOctNovDec"[t.tm_mon * 3], t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, t.tm_year + 1900LL);
}

static bool describeTimeZone(PyModule* module)
{
    constexpr time_t year = (365 * 24 + 6) * 3600;
    tzset();
    time_t january = time(nullptr) / year * year, july = january + year / 2;
    tm standard, daylight;
    if (localtime_r(&january, &standard)->tm_gmtoff > localtime_r(&july, &daylight)->tm_gmtoff)
        std::swap(standard, daylight);
    if (std::max(std::abs(standard.tm_gmtoff), std::abs(daylight.tm_gmtoff)) > 48 * 3600)
        return runtimeError("invalid GMT offset");
    return module->add("timezone", -standard.tm_gmtoff) && module->add("altzone", -daylight.tm_gmtoff) && module->add("daylight", standard.tm_gmtoff != daylight.tm_gmtoff)
        && module->add("tzname", tupleOf(format("%.9s", standard.tm_zone), format("%.9s", daylight.tm_zone)));
}
void didChangeTimeZone()
{
    ErrorSaver saver;
    JSValue module = orNone(loadedModule(ID(time)).value_or(JSValue()));
    isModule(module) ? void(describeTimeZone(as<PyModule>(module))) : tzset();
}

ONLY_WRITES(time, Nothing, time, time_ns, monotonic, monotonic_ns, perf_counter, perf_counter_ns)
PY_MACROS(addClocks, CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID, CLOCK_PROF, CLOCK_BOOTTIME, CLOCK_TAI, CLOCK_UPTIME, CLOCK_UPTIME_RAW, CLOCK_MONOTONIC_RAW_APPROX,
    CLOCK_UPTIME_RAW_APPROX)
PY_MODULE(time, "time")(PyModule* module)
{
    return describeTimeZone(module) && addClocks(module->dict) && module->add("_STRUCT_TM_ITEMS", 11) && module->add(TYPE(struct_time));
}
DEF(time, time)() { return pyFloat(timeToSeconds(wallTime())); }
DEF(time, time_ns)() { return pyInt(wallTime()); }
DEF(time, monotonic)() { return pyFloat(timeToSeconds(monotonicTime())); }
DEF(time, monotonic_ns)() { return pyInt(monotonicTime()); }
ALIAS(time, perf_counter, time, monotonic)
ALIAS(time, perf_counter_ns, time, monotonic_ns)
DEF(time, process_time)() { return pyFloat(timeToSeconds(readClock(CLOCK_PROCESS_CPUTIME_ID))); }
DEF(time, process_time_ns)() { return pyInt(readClock(CLOCK_PROCESS_CPUTIME_ID)); }
DEF(time, thread_time)() { return pyFloat(timeToSeconds(readClock(CLOCK_THREAD_CPUTIME_ID))); }
DEF(time, thread_time_ns)() { return pyInt(readClock(CLOCK_THREAD_CPUTIME_ID)); }
static std::optional<timespec> queryClock(int clock, int (*function)(clockid_t, timespec*))
{
    timespec time;
    return function(static_cast<clockid_t>(clock), &time) ? osError() : std::optional(time);
}
static std::optional<timespec> readClock(JSValue clock) { return queryClock(TRY_OR(return (clearError(), typeError("clk_id should be integer, not %s", typeOf(clock)->shortName())), toCInt(clock)), clock_gettime); }
static JSValue inSeconds(timespec time) { return pyFloat(time.tv_sec + time.tv_nsec * 1e-9); }
static JSValue setClock(int clock, Nanoseconds time)
{
    timespec split { divideTime(time, second, Round::Floor), (time % second + second) % second };
    return clock_settime(static_cast<clockid_t>(clock), &split) ? osError() : None;
}
DEF(time, clock_gettime)(JSValue clock) { return inSeconds(TRY(readClock(clock))); }
DEF(time, clock_gettime_ns)(JSValue clock)
{
    timespec time = TRY(readClock(clock));
    return pyInt(time.tv_sec * second + time.tv_nsec);
}
DEF(time, clock_settime, "(clk_id, time, /)")(int clock, JSValue time) { return setClock(clock, TRY(timeFromSeconds(time, Round::Floor))); }
DEF(time, clock_settime_ns, "(clk_id, time, /)")(int clock, JSValue time) { return setClock(clock, TRY(toInt64(time, "int64_t"))); }
DEF(time, clock_getres, "(clk_id, /)")(int clock) { return inSeconds(TRY(queryClock(clock, clock_getres))); }
#if !OS(DARWIN)
DEF(time, pthread_getcpuclockid, "(thread_id, /)")(Masked<unsigned long> thread)
{
    clockid_t clock;
    return (errno = pthread_getcpuclockid(std::bit_cast<pthread_t>(thread.value), &clock)) ? osError() : pyInt(clock);
}
#endif
DEF(time, sleep)(JSValue seconds)
{
    TRY(AUDIT("time.sleep", seconds));
    Nanoseconds timeout = TRY(timeFromSeconds(seconds));
    if (timeout < 0)
        return valueError("sleep length must be non-negative");
    return TRY(retryingCall([deadline = Deadline(timeout)] {
        Nanoseconds remaining = deadline.remaining();
        timespec time { remaining / second, remaining % second };
        return nanosleep(&time, nullptr);
    })) ? osError() : None;
}
DEF(time, gmtime, "(*args, /)")(const Args& args) { return structTime(TRY(breakDown("gmtime", args, gmtime_r))); }
DEF(time, localtime, "(*args, /)")(const Args& args) { return structTime(TRY(breakDown("localtime", args))); }
DEF(time, ctime, "(*args, /)")(const Args& args) { return asText(TRY(breakDown("ctime", args))); }
DEF(time, asctime, "(tuple=<unrepresentable>, /)")(JSValue tuple) { return asText(TRY(fromTuple(tuple, "asctime"))); }
DEF(time, mktime)(JSValue tuple)
{
    tm t = TRY(fromTuple(tuple, "mktime", false));
    t.tm_wday = -1;
    time_t result = mktime(&t);
    return result == -1 && t.tm_wday == -1 ? overflowError("mktime argument out of range") : pyFloat(result);
}
DEF(time, strftime, "(*args, /)")(const Args& args)
{
    Str pattern;
    JSValue tuple;
    TRY(parseTuple("strftime", args, 1, pattern, tuple));
    tm t = TRY(fromTuple(tuple, "strftime"));
    t.tm_isdst = std::clamp(t.tm_isdst, -1, 1);
    StrBuilder builder;
    std::wstring buffer(1024, 0);
    for (ssize i = 0; i < pattern.size();) {
        std::wstring piece;
        for (; i < pattern.size() && pattern[i] && pattern[i] < 128; ++i)
            piece += pattern[i];
        size_t length;
        while (!(length = wcsftime(buffer.data(), buffer.size(), piece.c_str(), &t)) && buffer.size() < 256 * piece.size())
            buffer.resize(buffer.size() * 2);
        builder.append(std::span(reinterpret_cast<const char32_t*>(buffer.data()), length));
        for (; i < pattern.size() && pattern[i] != '%'; ++i)
            builder.append(pattern[i]);
    }
    return builder.finish();
}
DEF(time, strptime, "(*args, /)")(const Args& args) { return apply(importAttr(ID(_strptime), ID(_strptime_time)), args); }
DEF(time, tzset)() { return noneIf(describeTimeZone(as<PyModule>(TRY(importModule(ID(time)))))); }
DEF(time, get_clock_info, "(name, /)")(const CString& name)
{
    for (auto [clockName, clock, constant] : { std::tuple { "time", CLOCK_REALTIME, "REALTIME" }, { "monotonic", monotonicClock, "MONOTONIC" }, { "perf_counter", monotonicClock, "MONOTONIC" },
        { "process_time", CLOCK_PROCESS_CPUTIME_ID, "PROCESS_CPUTIME_ID" }, { "thread_time", CLOCK_THREAD_CPUTIME_ID, "THREAD_CPUTIME_ID" } }) {
        if (name == clockName) {
            return namespaceOf({ { "implementation", format(isDarwin() && clock == monotonicClock ? "mach_absolute_time()" : "clock_gettime(CLOCK_%s)", constant) }, { "monotonic", pyBool(clock != CLOCK_REALTIME) }, { "adjustable", pyBool(clock == CLOCK_REALTIME) },
                { "resolution", TRY(time_clock_getres(clock)) } });
        }
    }
    return valueError("unknown clock");
}

#include "PyTime.inc"

} // namespace JSC::Py
