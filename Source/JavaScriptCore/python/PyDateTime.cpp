#include "config.h"
#include "PyCAPI.h"

#include "DateInstance.h"
#include "PyInterop.h"

#include <time.h>

namespace JSC::Py {

constexpr int maxYear = 9999, maxOrdinal = 3652059, maxDays = 999999999, million = 1000000, secondsPerDay = 86400;
constexpr int64_t epoch = 719163LL * secondsPerDay;

static bool isLeap(unsigned year) { return !(year % 4) && (year % 100 || !(year % 400)); }
static int daysBeforeMonth(int year, int month) { return std::array { 0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365 }[month] + (month > 2 && isLeap(year)); }
static int daysInMonth(int year, int month) { return daysBeforeMonth(year, month + 1) - daysBeforeMonth(year, month); }
static int ordinalOf(int year, int month, int day) { return (year - 1) * 365 + (year - 1) / 4 - (year - 1) / 100 + (year - 1) / 400 + daysBeforeMonth(year, month) + day; }
static int firstMondayOf(int year)
{
    int first = ordinalOf(year, 1, 1);
    int weekday = (first + 6) % 7;
    return first - weekday + (weekday > 3) * 7;
}
template<typename T> static T carry(T& low, int factor)
{
    T high = low / factor - (low % factor < 0);
    low -= high * factor;
    return high;
}

// The cells are laid out like the structures of datetime.h.
struct PyDelta : PyObject {
    PY_CELL(PyDelta, PyObject)
    using Atom = Self;
    static PyType* pythonType();
    Int128 total() const { return static_cast<Int128>(static_cast<int64_t>(days) * secondsPerDay + seconds) * million + microseconds; }
    JSValue totalObject() const { return pyIntSlow(total()); }
    ssize cachedHash { -1 };
    int days { 0 };
    int seconds { 0 };
    int microseconds { 0 };
};
struct PyDate : PyObject {
    PY_CELL(PyDate, PyObject)
    static PyType* pythonType();
    static constexpr size_t size = 4;
    int year() const { return data[0] << 8 | data[1]; }
    int ordinal() const { return ordinalOf(year(), data[2], data[3]); }
    ssize cachedHash { -1 };
    bool isAware { false };
    uint8_t data[7] { };
};
struct PyDateTime : PyDate {
    PY_CELL(PyDateTime, PyDate)
    static constexpr size_t size = 10, placeOfFold = 2;
    JSValue argumentForZone() { return this; }
    uint8_t moreData[3] { };
    uint8_t fold { 0 };
    PY_FIELDS(Untraversed<JSValue>, zone)
};
struct PyTimeOfDay : PyObject {
    PY_CELL(PyTimeOfDay, PyObject)
    static PyType* pythonType();
    static constexpr size_t size = 6, placeOfFold = 0;
    JSValue argumentForZone() { return None; }
    int ordinal() const { return 0; }
    ssize cachedHash { -1 };
    bool isAware { false };
    uint8_t data[6] { };
    uint8_t fold { 0 };
    PY_FIELDS(Untraversed<JSValue>, zone)
};
struct PyTimeZone : PyStandIn {
    PY_CELL(PyTimeZone, PyStandIn)
    PY_FIELDS(PyDelta*, offset, JSValue, name)
};
template<typename T> static std::span<uint8_t> dataOf(T* cell) { return { reinterpret_cast<uint8_t*>(cell) + OBJECT_OFFSETOF(T, data), T::size }; }

PY_TYPE(timedelta, "datetime.timedelta", PyDelta, object)
PY_TYPE(date, "datetime.date", PyDate, object)
PY_TYPE(IsoCalendarDate, "datetime.IsoCalendarDate", PyTuple, tuple)
PY_TYPE(tzinfo, "datetime.tzinfo", PyInstance, object)
PY_TYPE(timezone, "datetime.timezone", PyTimeZone, tzinfo)
PY_TYPE(time_, "datetime.time", PyTimeOfDay, object)
PY_TYPE(datetime, "datetime.datetime", PyDateTime, date)
PyType* PyDelta::pythonType() { return TYPE(timedelta); }
PyType* PyDate::pythonType() { return TYPE(date); }
PyType* PyTimeOfDay::pythonType() { return TYPE(time_); }
static bool isDelta(JSValue value) { return value.isCell() && isInstanceOf(value, TYPE(timedelta)); }
static bool isDate(JSValue value) { return value.isCell() && isInstanceOf(value, TYPE(date)); }
static bool isDateTime(JSValue value) { return value.isCell() && isInstanceOf(value, TYPE(datetime)); }
static bool isTime(JSValue value) { return value.isCell() && isInstanceOf(value, TYPE(time_)); }
static bool checkZone(JSValue zone) { return isNone(zone) || isInstanceOf(zone, TYPE(tzinfo)) || typeError("tzinfo argument must be None or of a tzinfo subclass, not type '%s'", zone); }

// timedelta

static PyDelta* newDelta(Int128 total, PyType* type = TYPE(timedelta))
{
    if (!total && type == TYPE(timedelta))
        return as<PyDelta>(LAZY(make<PyDelta>(type)));
    int64_t microseconds = total;
    int64_t seconds = microseconds == total ? carry(microseconds, million) : static_cast<int64_t>(carry(total, million));
    int64_t days = carry(seconds, secondsPerDay);
    if (std::abs(days) > maxDays)
        return overflowError(std::in_range<int>(days) ? "days=%d; must have magnitude <= %d" : "Python int too large to convert to C int", days, maxDays);
    auto* delta = make<PyDelta>(type);
    delta->days = days;
    delta->seconds = seconds;
    delta->microseconds = isValidIndex(total, million) ? total : microseconds;
    return delta;
}
static PyDelta* newDelta(int64_t days, int64_t seconds, int64_t microseconds, PyType* type = TYPE(timedelta)) { return newDelta(static_cast<Int128>(days * secondsPerDay + seconds) * million + microseconds, type); }

static PyTuple* checkedDivmod(JSValue a, JSValue b)
{
    JSValue result = TRY(divmod(a, b));
    if (!isTuple(result))
        return typeError("divmod() returned non-tuple (type %.200s)", result);
    return asTuple(result)->size() == 2 ? asTuple(result) : typeError("divmod() returned a tuple of size %zd", asTuple(result)->size());
}
static PyDelta* deltaFrom(JSValue microseconds, PyType* type = TYPE(timedelta))
{
    if (auto total = isExactInt(TRY(microseconds)) ? int64IfFits(microseconds) : std::nullopt)
        return newDelta(*total, type);
    int parts[2];
    for (int* part = parts; int unit : { million, secondsPerDay }) {
        PyTuple* pair = TRY(checkedDivmod(microseconds, pyInt(unit)));
        if (!isValidIndex(*part++ = TRY(toCInt(pair->at(1))), unit))
            return typeError("divmod() returned a value out of range");
        microseconds = pair->at(0);
    }
    return newDelta(TRY(toCInt(microseconds)), parts[1], parts[0], type);
}
static JSValue divideNearest(JSValue a, JSValue b) { return deltaFrom(TRY(isInt(a) && isInt(b) ? intDivmodNear(a, b) : typeError("non-integer arguments in division"))->at(0)); }
static JSValue scaleByFloat(JSValue delta, JSValue factor, bool divides)
{
    JSValue ratio = TRY(callMethod(factor, ID(as_integer_ratio)));
    if (!isTuple(ratio))
        return typeError("unexpected return type from as_integer_ratio(): expected tuple, not '%.200s'", ratio);
    if (asTuple(ratio)->size() != 2)
        return valueError("as_integer_ratio() must return a 2-tuple");
    return divideNearest(TRY(multiply(as<PyDelta>(delta)->totalObject(), asTuple(ratio)->at(divides))), asTuple(ratio)->at(!divides));
}

ONLY_WRITES(timedelta, Nothing, ALL)
NEW(timedelta)(PyType* type, JSValue days, JSValue seconds, JSValue microseconds, JSValue milliseconds, JSValue minutes, JSValue hours, JSValue weeks)
{
    JSValue sum = pyInt(0);
    Int128 small = 0;
    double leftOver = 0;
    for (auto [name, value, unit] : { std::tuple { "microseconds", microseconds, 1LL }, { "milliseconds", milliseconds, 1000 }, { "seconds", seconds, million }, { "minutes", minutes, 60LL * million },
        { "hours", hours, 3600LL * million }, { "days", days, 86400LL * million }, { "weeks", weeks, 604800LL * million } }) {
        if (value.isInt32())
            small += static_cast<Int128>(value.asInt32()) * unit;
        else if (isInt(value))
            sum = TRY(add(sum, TRY(multiply(value, pyInt(unit)))));
        else if (double whole; isFloat(value)) {
            double fraction = std::modf(floatValue(value), &whole);
            sum = TRY(add(sum, TRY(multiply(TRY(intFromDouble(whole)), pyInt(unit)))));
            leftOver += std::modf(fraction * unit, &whole);
            small += static_cast<int64_t>(whole);
        } else
            return typeError("unsupported type for timedelta %s component: %s", name, value);
    }
    if (sum == pyInt(0) && !leftOver)
        return newDelta(small, type);
    if (small)
        sum = TRY(add(sum, pyIntSlow(small)));
    if (double whole = std::round(leftOver); leftOver) {
        if (std::abs(whole - leftOver) == 0.5) {
            bool isOdd = TRY(isTrue(bitAnd(sum, pyInt(1))));
            whole = 2 * std::round((leftOver + isOdd) * 0.5) - isOdd;
        }
        sum = add(sum, pyInt(static_cast<int>(whole)));
    }
    return deltaFrom(sum, type);
}
MEMBER(timedelta, days, days)
MEMBER(timedelta, seconds, seconds)
MEMBER(timedelta, microseconds, microseconds)
CONSTANT(timedelta, resolution, newDelta(1))
CONSTANT(timedelta, min, newDelta(-maxDays, 0, 0))
CONSTANT(timedelta, max, newDelta(maxDays + 1, 0, -1))
#define BOTH_DELTAS(...) (isDelta(a) && isDelta(b) ? JSValue(__VA_ARGS__) : NotImplemented)
SLOT(timedelta, nb_add)(JSValue a, JSValue b) { return BOTH_DELTAS(newDelta(as<PyDelta>(a)->total() + as<PyDelta>(b)->total())); }
SLOT(timedelta, nb_subtract)(JSValue a, JSValue b) { return BOTH_DELTAS(newDelta(as<PyDelta>(a)->total() - as<PyDelta>(b)->total())); }
SLOT(timedelta, nb_remainder)(JSValue a, JSValue b) { return BOTH_DELTAS(deltaFrom(remainder(as<PyDelta>(a)->totalObject(), as<PyDelta>(b)->totalObject()))); }
SLOT(timedelta, tp_richcompare)(JSValue a, JSValue b, CompareOp op) { return BOTH_DELTAS(pyBool(compareWith(op, as<PyDelta>(a)->total(), as<PyDelta>(b)->total()))); }
SLOT(timedelta, nb_divmod)(JSValue a, JSValue b)
{
    TRY_OR(return NotImplemented, isDelta(a) && isDelta(b));
    PyTuple* pair = TRY(checkedDivmod(as<PyDelta>(a)->totalObject(), as<PyDelta>(b)->totalObject()));
    return tupleOf(pair->at(0), TRY(deltaFrom(pair->at(1))));
}
SLOT(timedelta, nb_multiply)(JSValue a, JSValue b)
{
    if (!isDelta(a))
        std::swap(a, b);
    return isInt(b) ? deltaFrom(multiply(b, as<PyDelta>(a)->totalObject())) : isFloat(b) ? scaleByFloat(a, b, false) : NotImplemented;
}
SLOT(timedelta, nb_floor_divide)(JSValue a, JSValue b) { return isInt(b) ? deltaFrom(floorDivide(as<PyDelta>(a)->totalObject(), b)) : BOTH_DELTAS(floorDivide(as<PyDelta>(a)->totalObject(), as<PyDelta>(b)->totalObject())); }
SLOT(timedelta, nb_true_divide)(JSValue a, JSValue b)
{
    return isFloat(b) ? scaleByFloat(a, b, true) : isInt(b) ? divideNearest(as<PyDelta>(a)->totalObject(), b) : BOTH_DELTAS(trueDivide(as<PyDelta>(a)->totalObject(), as<PyDelta>(b)->totalObject()));
}
SLOT(timedelta, nb_negative)(PyDelta* self) { return newDelta(-self->total()); }
SLOT(timedelta, nb_positive)(PyDelta* self) { return newDelta(self->total()); }
SLOT(timedelta, nb_absolute)(PyDelta* self) { return newDelta(self->days < 0 ? -self->total() : self->total()); }
SLOT(timedelta, nb_bool)(PyDelta* self) { return !!self->total(); }
static PyTuple* stateOf(PyDelta* self) { return tupleOf(pyInt(self->days), pyInt(self->seconds), pyInt(self->microseconds)); }
SLOT(timedelta, tp_hash)(PyDelta* self) { return self->cachedHash != -1 ? self->cachedHash : self->cachedHash = *hash(stateOf(self)); }
SLOT(timedelta, tp_repr)(PyDelta* self)
{
    StrBuilder builder;
    for (auto [name, value] : { std::pair { "days", self->days }, { "seconds", self->seconds }, { "microseconds", self->microseconds } }) {
        if (value)
            builder.appendFormat("%s%s=%d", builder.isEmpty() ? "" : ", ", name, value);
    }
    return format("%s(%U)", self, builder.isEmpty() ? STR("0") : builder.finish());
}
SLOT(timedelta, tp_str)(PyDelta* self)
{
    StrBuilder builder;
    if (self->days)
        builder.appendFormat("%d day%s, ", self->days, std::abs(self->days) == 1 ? "" : "s");
    builder.appendFormat(self->microseconds ? "%d:%02d:%02d.%06d" : "%d:%02d:%02d", self->seconds / 3600, self->seconds / 60 % 60, self->seconds % 60, self->microseconds);
    return builder.finish();
}
DEF(timedelta, total_seconds)(PyDelta* self) { return trueDivide(self->totalObject(), pyInt(million)); }
DEF(timedelta, __reduce__)(PyDelta* self) { return tupleOf(typeOf(self), stateOf(self)); }

// Time zones

static bool checkOffset(PyDelta* offset)
{
    return !offset->days || (offset->days == -1 && (offset->seconds || offset->microseconds)) || valueError("offset must be a timedelta strictly between -timedelta(hours=24) and timedelta(hours=24), not %R", offset);
}
static JSValue makeTimeZone(PyDelta* offset, JSValue name = { })
{
    auto* zone = make<PyTimeZone>(TYPE(timezone));
    zone->offset = offset;
    zone->name = name;
    return isCounting(offset) || isCounting(name) ? zone : neverCount(zone);
}
static JSValue utc() { return LAZY(bindToSymbol(makeTimeZone(newDelta(0)), UTCSymbol)); }
JSValue utcZone() { return utc(); }
static JSValue newTimeZone(PyDelta* offset, JSValue name) { return !name && !offset->total() ? utc() : checkOffset(offset) ? makeTimeZone(offset, name) : JSValue(); }

static JSValue offsetFrom(JSValue zone, JSString* method, JSValue argument)
{
    if (!zone)
        return None;
    if (isExactly(zone, TYPE(timezone)))
        return method == ID(dst) ? None : as<PyTimeZone>(zone)->offset.bits();
    JSValue offset = TRY(callAttr(zone, method, argument));
    if (!isNone(offset) && !isDelta(offset))
        return typeError("tzinfo.%U() must return None or timedelta, not '%.200s'", method, offset);
    return isNone(offset) ? None : checkOffset(as<PyDelta>(offset)) ? offset : JSValue();
}
template<typename T> static JSValue utcOffset(T* self) { return offsetFrom(self->zone, ID(utcoffset), self->argumentForZone()); }
static JSValue zoneName(JSValue zone, JSValue argument)
{
    JSValue name = zone ? TRY(callMethod(zone, ID(tzname), argument)) : None;
    return isNone(name) || isStr(name) ? name : typeError("tzinfo.tzname() must return None or a string, not '%s'", name);
}
static bool appendOffset(StrBuilder& builder, JSValue offset, const char* separator)
{
    if (isNone(TRY(offset)))
        return true;
    int64_t microseconds = std::abs(static_cast<int64_t>(as<PyDelta>(offset)->total()));
    int64_t seconds = carry(microseconds, million);
    return builder.appendFormat(microseconds ? "%c%02d%s%02d%s%02d.%06d" : seconds % 60 ? "%c%02d%s%02d%s%02d" : "%c%02d%s%02d", as<PyDelta>(offset)->days < 0 ? '-' : '+', seconds / 3600, separator, seconds / 60 % 60, separator,
        seconds % 60, microseconds);
}
static bool isSameOffset(JSValue a, JSValue b) { return a == b || (!isNone(a) && !isNone(b) && as<PyDelta>(a)->total() == as<PyDelta>(b)->total()); }

// The fields of dates and times

struct Moment {
    static Moment ofDate(PyDate* date) { return { date->year(), date->data[2], date->data[3] }; }
    static Moment of(PyTimeOfDay* time) { return Moment { 1900 }.at(time); }
    static Moment of(PyDateTime* time) { return ofDate(time).at(time); }
    static Moment of(const tm& time) { return { time.tm_year + 1900, time.tm_mon + 1, time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec }; }
    template<typename T> Moment at(T* time) const
    {
        auto data = dataOf(time).last(6);
        return { year, month, day, data[0], data[1], data[2], data[3] << 16 | data[4] << 8 | data[5], orNone(time->zone), time->fold };
    }
    void setOrdinal(int ordinal)
    {
        int n = ordinal - 1;
        int n400 = carry(n, 146097), n100 = carry(n, 36524), n4 = carry(n, 1461), n1 = carry(n, 365);
        bool isLastDay = n1 == 4 || n100 == 4;
        year = n400 * 400 + n100 * 100 + n4 * 4 + n1 + !isLastDay;
        month = isLastDay ? 12 : (n + 50) >> 5;
        month -= !isLastDay && daysBeforeMonth(year, month) > n;
        day = isLastDay ? 31 : n - daysBeforeMonth(year, month) + 1;
    }
    bool addDays(int count)
    {
        int ordinal = ordinalOf(year, month, day) + count;
        if (ordinal < 1 || ordinal > maxOrdinal)
            return overflowError("date value out of range");
        isValidIndex(day + count - 1, 28) ? void(day += count) : setOrdinal(ordinal);
        return true;
    }
    bool setWeek(int week, int weekday)
    {
        TRY(checkYear());
        if (week <= 0 || week > (firstMondayOf(year + 1) - firstMondayOf(year)) / 7)
            return valueError("Invalid week: %d", week);
        if (weekday <= 0 || weekday >= 8)
            return valueError("Invalid weekday: %d (range is [1, 7])", weekday);
        setOrdinal(firstMondayOf(year) + (week - 1) * 7 + weekday - 1);
        return true;
    }
    bool checkYear() const { return isValidIndex(year - 1LL, maxYear) || valueError("year must be in %d..%d, not %d", 1, maxYear, year); }
    bool checkDate() const
    {
        TRY(checkYear());
        if (month < 1 || month > 12)
            return valueError("month must be in 1..12, not %d", month);
        return isValidIndex(day - 1LL, daysInMonth(year, month)) || valueError("day %i must be in range 1..%d for month %i in year %i", day, daysInMonth(year, month), month, year);
    }
    bool checkTime() const
    {
        for (auto [name, value, limit] : { std::tuple { "hour", hour, 24 }, { "minute", minute, 60 }, { "second", second, 60 }, { "microsecond", microsecond, million } })
            TRY(isValidIndex(value, limit) || valueError("%s must be in 0..%d, not %i", name, limit - 1, value));
        return (isValidIndex(fold, 2) || valueError("fold must be either 0 or 1, not %i", fold)) && checkZone(zone);
    }
    bool parse(const char* name, const Args& args, uint8_t first, uint8_t count, uint8_t required = 0)
    {
        static constexpr const char* names[] = { "year", "month", "day", "hour", "minute", "second", "microsecond", "tzinfo", "fold" };
        Signature signature { name, names + first, count, 0, required, static_cast<uint8_t>(count - (count > 3)) };
        JSValue buffer[std::size(names)];
        const JSValue* values = TRY(signature.bind(args, buffer));
        int* fields[] = { &year, &month, &day, &hour, &minute, &second, &microsecond, nullptr, &fold };
        for (int i = 0; i < count; ++i)
            TRY(!values[i] || (fields[first + i] ? convert(values[i], *fields[first + i], { signature, i }) : !!(zone = values[i])));
        return true;
    }
    int secondOfDay() const { return (hour * 60 + minute) * 60 + second; }
    std::optional<int64_t> seconds() const { return TRY(checkYear()), static_cast<int64_t>(ordinalOf(year, month, day)) * secondsPerDay + secondOfDay(); }
    JSValue timeTuple(int isDaylightTime) const
    {
        return call(importAttr(ID(time), ID(struct_time)), tupleOf(pyInt(year), pyInt(month), pyInt(day), pyInt(hour), pyInt(minute), pyInt(second), pyInt((ordinalOf(year, month, day) + 6) % 7),
            pyInt(daysBeforeMonth(year, month) + day), pyInt(isDaylightTime)));
    }
    JSValue asText() const
    {
        return format("%.3s %.3s %2d %02d:%02d:%02d %04d", &"MonTueWedThuFriSatSun"[(ordinalOf(year, month, day) + 6) % 7 * 3], &"JanFebMarAprMayJunJulAugSepOctNovDec"[month * 3 - 3], day, hour, minute, second, year);
    }

    int year { 0 }, month { 1 }, day { 1 }, hour { 0 }, minute { 0 }, second { 0 }, microsecond { 0 };
    JSValue zone { None };
    int fold { 0 };
};

static std::array<uint8_t, 10> dataOf(const Moment& moment)
{
    std::array<uint8_t, 10> data;
    return std::ranges::copy(std::array { moment.year >> 8, moment.year, moment.month, moment.day, moment.hour, moment.minute, moment.second, moment.microsecond >> 16, moment.microsecond >> 8, moment.microsecond }, data.begin()), data;
}
static_assert(DateInstance::offsetOfInternalNumber() == OBJECT_OFFSETOF(PyDate, cachedHash) && DateInstance::offsetOfCachedGregorianDateTime() == sizeof(PyDateTime));
bool refreshDate(JSCell* cell)
{
    auto time = TRY(static_cast<DateInstance*>(cell)->gregorianDateTimeUTC(vm().dateCache));
    int64_t milliseconds = std::floor(static_cast<DateInstance*>(cell)->internalNumber());
    auto* self = static_cast<PyDateTime*>(TRY(time.year() > 0 && time.year() <= maxYear ? cell : nullptr));
    std::ranges::copy(dataOf({ time.year(), time.month() + 1, time.monthDay(), time.hour(), time.minute(), time.second(), (carry(milliseconds, 1000), static_cast<int>(milliseconds) * 1000) }), dataOf(self).begin());
    return reinterpret_cast<JSValue&>(self->zone) = utc(), self->fold = 0, self->isAware = true;
}
template<> bool checkSelf<PyDate*>(JSValue self) { return !isForeign(self) || refreshDate(self.asCell()) || valueError("Invalid Date"); }
template<> bool checkSelf<PyDateTime*>(JSValue self) { return checkSelf<PyDate*>(self); }
static PyType* typeOfResults(PyType* type) { return type->involvesJS && type->isSubtypeOf(asType(supportAttr(ID(_Date)))) ? TYPE(datetime) : type; }

template<typename T> static T* withData(PyType* type, Bytes data, JSValue zone, bool fold)
{
    T* cell = allocateAs<T>(type);
    std::ranges::copy(data, dataOf(cell).begin());
    if constexpr (!std::same_as<T, PyDate>) {
        cell->zone = unlessNone(zone);
        cell->isAware = !isNone(zone);
        cell->fold = fold;
    }
    return type->spec && !isCounting(zone) ? neverCount(cell) : cell;
}
template<typename T> static T* instantiate(PyType* type, const Moment& moment)
{
    TRY((std::same_as<T, PyTimeOfDay> || moment.checkDate()) && (std::same_as<T, PyDate> || moment.checkTime()));
    return withData<T>(type, Bytes(dataOf(moment)).subspan(std::same_as<T, PyTimeOfDay> * 4, T::size), moment.zone, moment.fold);
}
// A subclass is called.
template<typename T> static JSValue construct(PyType* type, const Moment& moment)
{
    if ((type = typeOfResults(type))->spec)
        return type == TYPE(datetime) ? JSValue(instantiate<PyDateTime>(type, moment)) : instantiate<T>(type, moment);
    JSValue values[] = { pyInt(moment.year), pyInt(moment.month), pyInt(moment.day), pyInt(moment.hour), pyInt(moment.minute), pyInt(moment.second), pyInt(moment.microsecond), moment.zone, pyInt(moment.fold) };
    constexpr int first = std::same_as<T, PyTimeOfDay> * 3;
    return apply(type, { values + first, std::same_as<T, PyDate> ? 3 : 8 - first, moment.fold ? tupleOf(ID(fold)) : nullptr });
}
template<typename T> static JSValue constructFrom(PyType* type, const Args& args, const char* name, uint8_t first, uint8_t count)
{
    auto isState = [](const auto& state) { return state.size() == T::size && (std::same_as<T, PyTimeOfDay> ? (state[0] & 0x7f) < 24 : (state[2] & (std::same_as<T, PyDate> ? ~0U : 0x7f)) - 1U < 12); };
    JSValue state = args.size() <= 1 + (count > 3) ? args.get(0) : JSValue();
    if (state && isStr(state) && isState(Str(state)) && !(state = encodeLatin1(state)))
        return swallow(ty().UnicodeEncodeError) ? valueError("Failed to encode latin1 string when unpickling a %s object. pickle.load(data, encoding='latin1') is assumed.", name) : Failure();
    if (!state || !isBytes(state) || !isState(asBytesObject(state)->span())) {
        Moment moment;
        TRY_KEEPING(moment.parse(name, args, first, count, 3 - first));
        return instantiate<T>(type, moment);
    }
    if (!checkZone(orNone(args.get(1))))
        return clearError(), typeError("bad tzinfo state arg");
    T* cell = withData<T>(type, asBytesObject(state)->span(), orNone(args.get(1)), false);
    if constexpr (!std::same_as<T, PyDate>) {
        cell->fold = cell->data[T::placeOfFold] >> 7;
        cell->data[T::placeOfFold] &= 0x7f;
    }
    return cell;
}
template<typename T> static JSValue reduce(T* self, int protocol)
{
    PyBytes* state = newBytes(dataOf(self));
    state->data()[T::placeOfFold] |= (protocol > 3 && self->fold) << 7;
    return tupleOf(typeOf(self), self->zone ? tupleOf(state, self->zone) : tupleOf(state));
}
template<typename T> static int compareData(T* a, T* b) { return memcmp(dataOf(a).data(), dataOf(b).data(), T::size); }
template<typename T> static T* withFold(T* self, bool fold) { return withData<T>(typeOf(self), dataOf(self), orNone(self->zone), fold); }
template<typename T> static Int128 microsecondsOf(T* self)
{
    Moment moment = Moment::of(self);
    return (static_cast<int64_t>(self->ordinal()) * secondsPerDay + moment.secondOfDay()) * million + moment.microsecond;
}
template<typename T> static Size hashOf(T* self)
{
    if (self = isForeign(self) ? withFold(self, false) : self; self->cachedHash != -1)
        return self->cachedHash;
    JSValue offset = TRY(utcOffset(self->fold ? withFold(self, false) : self));
    return self->cachedHash = isNone(offset) ? hashBytes(dataOf(self)) : *hash(newDelta(microsecondsOf(self) - as<PyDelta>(offset)->total()));
}
template<typename T> static JSValue finishISOFormat(StrBuilder& builder, T* self, std::string_view timespec)
{
    Moment moment = Moment::of(self);
    for (auto [name, pattern] : { std::pair { "hours", "%02d" }, { "minutes", "%02d:%02d" }, { "seconds", "%02d:%02d:%02d" }, { "milliseconds", "%02d:%02d:%02d.%03d" }, { "microseconds", "%02d:%02d:%02d.%06d" } }) {
        if (name != (timespec != "auto" ? timespec : moment.microsecond ? "microseconds" : "seconds"))
            continue;
        builder.appendFormat(pattern, moment.hour, moment.minute, moment.second, moment.microsecond / (timespec == "milliseconds" ? 1000 : 1));
        TRY(appendOffset(builder, utcOffset(self), ":"));
        return builder.finish();
    }
    return valueError("Unknown timespec value");
}
static void appendTime(StrBuilder& builder, const Moment& moment) { builder.appendFormat(moment.microsecond ? "%d, %d, %d, %d" : moment.second ? "%d, %d, %d" : "%d, %d", moment.hour, moment.minute, moment.second, moment.microsecond); }

static JSValue formatTime(const Moment& moment, StrObject patternObject, JSValue timeTuple, JSValue argumentForZone)
{
    JSValue strftime = TRY(importAttr(ID(time), ID(strftime)));
    Str pattern(patternObject.value);
    StrBuilder builder;
    JSValue replacements[3];
    ssize start = 0;
    for (ssize i = 0, end; (end = pattern.find('%', i)) >= 0 && end + 1 < pattern.size();) {
        char32_t c = pattern[end + 1];
        bool hasColon = c == ':' && end + 2 < pattern.size() && pattern[end + 2] == 'z';
        i = end + 2 + hasColon;
        JSValue replacement;
        if (c == 'z' || hasColon) {
            if (StrBuilder offset; !replacements[hasColon])
                replacements[hasColon] = TRY(appendOffset(offset, offsetFrom(unlessNone(moment.zone), ID(utcoffset), argumentForZone), hasColon ? ":" : "")) ? offset.finish() : nullptr;
            replacement = replacements[hasColon];
        } else if (c == 'Z') {
            if (JSValue name = replacements[2] ? JSValue() : TRY(zoneName(unlessNone(moment.zone), argumentForZone)))
                replacements[2] = isNone(name) ? emptyStr() : TRY(callMethod(name, ID(replace), STR("%"), STR("%%")));
            if (!isStr(replacement = replacements[2]))
                return typeError("tzname.replace() did not return a string");
        } else if (c == 'f')
            replacement = format("%06d", moment.microsecond);
        else if (c == 'Y' || c == 'G' || c == 'F' || c == 'C') {
            int64_t year = TRY(toInt64(TRY(sequenceItem(timeTuple, 0))));
            if (year >= 1000)
                continue;
            if (c == 'G')
                year = TRY(toInt64(TRY(toInt(TRY(call(strftime, STR("%G"), timeTuple))))));
            Str text = format(c == 'F' ? "%04ld-%%m-%%d" : "%04ld", year);
            replacement = text.substring(0, text.size() - (c == 'C') * 2);
        } else
            continue;
        builder.append(pattern, std::exchange(start, i), end);
        TRY(builder.appendStr(replacement));
    }
    builder.append(pattern, start, pattern.size());
    return call(strftime, start ? TRY(builder.finish()) : patternObject.value, timeTuple);
}

// ISO 8601. The text ends with NUL.

static bool parseDigits(const char*& p, int& result, ssize min, ssize max)
{
    const char* start = p;
    for (result = 0; p - start < max && isASCIIDigit(*p); ++p)
        result = result * 10 + *p - '0';
    return p - start >= min;
}
static bool parseDigits(const char*& p, int& result, ssize count) { return parseDigits(p, result, count, count); }
static bool parseDate(const char* text, size_t length, Moment& moment)
{
    const char* p = text;
    TRY(parseDigits(p, moment.year, 4));
    bool usesSeparator = *p == '-';
    p += usesSeparator;
    if (*p != 'W')
        return parseDigits(p, moment.month, 2) && (!usesSeparator || *p++ == '-') && parseDigits(p, moment.day, 2);
    int week, day = 1;
    TRY(parseDigits(++p, week, 2) && (static_cast<size_t>(p - text) >= length || ((!usesSeparator || *p++ == '-') && parseDigits(p, day, 1))));
    return moment.setWeek(week, day) || (clearError(), false);
}
// Whether anything follows.
static Truth parseClock(const char* p, const char* end, Moment& moment)
{
    bool hasSeparator = true;
    for (int* field : { &moment.hour, &moment.minute, &moment.second }) {
        TRY(parseDigits(p, *field, 2));
        char c = *p++;
        hasSeparator &= field != &moment.hour || c == ':';
        if (c == '.' || c == ',') {
            TRY(field == &moment.second && p < end);
            break;
        }
        if (p >= end)
            return !!c;
        TRY(!hasSeparator || (c == ':' && field != &moment.second));
        p -= !hasSeparator;
    }
    ssize count = std::min<ssize>(end - p, 6);
    TRY(parseDigits(p, moment.microsecond, count));
    for (; count < 6; ++count)
        moment.microsecond *= 10;
    return !!p[strspn(p, "0123456789")];
}
// Raises only if the offset is out of range.
static bool parseTime(std::string_view text, Moment& moment, std::optional<int64_t>& offset)
{
    const char* zone = text.data() + (text.empty() ? 1 : std::min(text.find_first_of("Z+-"), text.size()));
    bool isFollowed = TRY(parseClock(text.data(), zone, moment));
    if (zone == text.end())
        return !isFollowed;
    offset = 0;
    if (*zone == 'Z')
        return !zone[1];
    Moment clock;
    Truth hasExcess = parseClock(zone + 1, text.end(), clock);
    offset = (static_cast<int64_t>(clock.secondOfDay()) * million + clock.microsecond) * (*zone == '-' ? -1 : 1);
    return clock.checkTime() && hasExcess == false;
}
static ssize findSeparator(std::string_view text)
{
    if (text.size() == 7)
        return 7;
    if (text[4] == '-')
        return text[5] != 'W' ? 10 : text.size() == 8 || text[8] != '-' ? 8 : text.size() == 9 ? -1 : text.size() > 10 && isASCIIDigit(text[10]) ? 8 : 10;
    size_t end = 7 + strspn(text.data() + 7, "0123456789");
    return text[4] != 'W' ? 8 : end < 9 ? end : 7 + end % 2;
}
static Failure invalidFormat(StrObject text) { return hasError() && !swallow(ty().UnicodeEncodeError) ? Failure() : valueError("Invalid isoformat string: %R", text.value); }
static bool checkMidnight(const Moment& moment) { return !(moment.minute || moment.second || moment.microsecond) || valueError("minute, second, and microsecond must be 0 when hour is 24"); }

// Local time

static std::optional<tm> breakDown(time_t when, bool isLocal = true)
{
    tm result;
    errno = EINVAL;
    return (isLocal ? localtime_r : gmtime_r)(&when, &result) ? std::optional(result) : osError();
}
static std::optional<int64_t> local(int64_t seconds) { return Moment::of(TRY(breakDown(seconds - epoch))).seconds(); }
static std::optional<int64_t> localToSeconds(const Moment& moment, bool fold)
{
    int64_t t = TRY(moment.seconds());
    int64_t a = TRY(local(t)) - t;
    int64_t u1 = t - a;
    int64_t t1 = TRY(local(u1));
    int64_t probe = fold ? u1 + secondsPerDay : u1 - secondsPerDay;
    int64_t b = t1 == t ? TRY(local(probe)) - probe : t1 - u1;
    if (t1 == t && a == b)
        return u1;
    int64_t u2 = t - b;
    return TRY(local(u2)) == t ? u2 : t1 == t ? u1 : fold ? std::min(u1, u2) : std::max(u1, u2);
}
static JSValue localZoneAt(time_t when)
{
    tm time = TRY(breakDown(when));
    return newTimeZone(newDelta(0, time.tm_gmtoff, 0), time.tm_zone ? decodeLocale(time.tm_zone) : nullptr);
}
static JSValue fromTimestamp(PyType* type, std::pair<int64_t, long> when, bool isLocal, JSValue zone = None)
{
    Moment moment = Moment::of(TRY(breakDown(when.first, isLocal)));
    moment.second = std::min(moment.second, 59);
    moment.microsecond = when.second;
    moment.zone = zone;
    if (isLocal) {
        int64_t seconds = TRY(moment.seconds());
        int64_t transition = seconds - TRY(local(epoch + when.first - secondsPerDay)) - secondsPerDay;
        moment.fold = transition < 0 && TRY(local(epoch + when.first + transition)) == seconds;
    }
    JSValue result = TRY(construct<PyDateTime>(type, moment));
    return isNone(zone) ? result : callMethod(zone, ID(fromutc), result);
}
static std::pair<int64_t, long> now()
{
    int64_t microseconds = divideTime(wallTime(), 1000, Round::HalfEven), seconds = divideTime(microseconds, million, Round::Floor);
    return { seconds, microseconds - seconds * million };
}

// date

ONLY_WRITES(date, Nothing, ALL)
NEW(date)(PyType* type, const Args& args) { return constructFrom<PyDate>(type, args, "date", 0, 3); }
GETTER(date, year)(PyDate* self) { return pyInt(self->year()); }
GETTER(date, month)(PyDate* self) { return pyInt(self->data[2]); }
GETTER(date, day)(PyDate* self) { return pyInt(self->data[3]); }
CONSTANT(date, min, instantiate<PyDate>(TYPE(date), { 1 }))
CONSTANT(date, max, instantiate<PyDate>(TYPE(date), { maxYear, 12, 31 }))
CONSTANT(date, resolution, newDelta(1, 0, 0))
CLASSMETHOD(date, fromtimestamp)(PyType* type, JSValue timestamp)
{
    Moment moment = Moment::of(TRY(breakDown(TRY(toTimeT(timestamp)))));
    return construct<PyDate>(type, { moment.year, moment.month, moment.day });
}
CLASSMETHOD(date, today)(PyType* type) { return type == TYPE(date) ? date_fromtimestamp(type, pyInt(now().first)) : callMethod(type, ID(fromtimestamp), TRY(call(importAttr(ID(time), ID(time))))); }
CLASSMETHOD(date, fromordinal)(PyType* type, int ordinal)
{
    Moment moment;
    return ordinal < 1 ? valueError("ordinal must be >= 1") : (moment.setOrdinal(ordinal), construct<PyDate>(type, moment));
}
CLASSMETHOD(date, fromisoformat)(PyType* type, StrObject string)
{
    Moment moment;
    auto text = utf8(string);
    return text && (text->length() == 7 || text->length() == 8 || text->length() == 10) && parseDate(*text, text->length(), moment) ? construct<PyDate>(type, moment) : invalidFormat(string);
}
CLASSMETHOD(date, fromisocalendar)(PyType* type, int year, int week, int day)
{
    Moment moment { year };
    TRY(moment.setWeek(week, day));
    return construct<PyDate>(type, moment);
}
CLASSMETHOD(date, strptime)(PyType* type, StrObject string, StrObject pattern) { return callMethod(importModule(ID(_strptime)), ID(_strptime_datetime_date), type, string, pattern); }
static JSValue addDays(JSValue date, int count)
{
    Moment moment = Moment::ofDate(as<PyDate>(date));
    TRY(moment.addDays(count));
    return construct<PyDate>(typeOf(date), moment);
}
SLOT(date, nb_add)(JSValue a, JSValue b) { return isDateTime(a) || isDateTime(b) ? NotImplemented : isDelta(b) ? addDays(a, as<PyDelta>(b)->days) : isDelta(a) ? addDays(b, as<PyDelta>(a)->days) : NotImplemented; }
SLOT(date, nb_subtract)(JSValue a, JSValue b)
{
    if (isDateTime(a) || isDateTime(b) || !isDate(a))
        return NotImplemented;
    return isDate(b) ? newDelta(as<PyDate>(a)->ordinal() - as<PyDate>(b)->ordinal(), 0, 0) : isDelta(b) ? addDays(a, -as<PyDelta>(b)->days) : NotImplemented;
}
SLOT(date, tp_repr)(PyDate* self) { return format("%s(%d, %d, %d)", self, self->year(), self->data[2], self->data[3]); }
SLOT(date, tp_str)(JSValue self) { return callMethod(self, ID(isoformat)); }
SLOT(date, tp_richcompare)(PyDate* self, JSValue other, CompareOp op) { return isDate(other) && !isDateTime(other) ? pyBool(compareWith(op, compareData(self, as<PyDate>(other)), 0)) : NotImplemented; }
SLOT(date, tp_hash)(PyDate* self) { return isForeign(self) ? hashBytes(dataOf(self)) : self->cachedHash != -1 ? self->cachedHash : self->cachedHash = hashBytes(dataOf(self)); }
DEF(date, isoformat)(PyDate* self) { return format("%04d-%02d-%02d", self->year(), self->data[2], self->data[3]); }
DEF(date, ctime)(PyDate* self) { return Moment::ofDate(self).asText(); }
DEF(date, strftime)(PyDate* self, StrObject pattern) { return formatTime(isDateTime(self) ? Moment::of(as<PyDateTime>(self)) : Moment(), pattern, TRY(callMethod(self, ID(timetuple))), self); }
DEF(date, __format__)(JSValue self, StrObject pattern) { return asStr(pattern)->length() ? callMethod(self, ID(strftime), pattern) : strObject(self); }
DEF(date, timetuple)(PyDate* self) { return Moment::ofDate(self).timeTuple(-1); }
DEF(date, toordinal)(PyDate* self) { return pyInt(self->ordinal()); }
DEF(date, weekday)(PyDate* self) { return pyInt((self->ordinal() + 6) % 7); }
DEF(date, isoweekday)(PyDate* self) { return pyInt((self->ordinal() + 6) % 7 + 1); }
DEF(date, replace)(PyDate* self, const Args& args)
{
    Moment moment = Moment::ofDate(self);
    TRY_KEEPING(moment.parse("replace", args, 0, 3));
    return construct<PyDate>(typeOf(self), moment);
}
ALIAS(date, __replace__, date, replace)
DEF(date, __reduce__)(PyDate* self) { return tupleOf(typeOf(self), tupleOf(newBytes(dataOf(self)))); }

NEW(IsoCalendarDate, "(year, week, weekday)")(PyType* type, int year, int week, int weekday)
{
    PyTuple* result = PyTuple::create(type, 3);
    copyValues(result->data(), { { pyInt(year), pyInt(week), pyInt(weekday) } });
    return result;
}
SLOT(IsoCalendarDate, tp_repr)(PyTuple* self) { return format("%.200s(year=%S, week=%S, weekday=%S)", self, self->at(0), self->at(1), self->at(2)); }
GETTER(IsoCalendarDate, year)(PyTuple* self) { return self->at(0); }
GETTER(IsoCalendarDate, week)(PyTuple* self) { return self->at(1); }
GETTER(IsoCalendarDate, weekday)(PyTuple* self) { return self->at(2); }
DEF(IsoCalendarDate, __reduce__)(PyTuple* self) { return tupleOf(ty().tuple, tupleOf(newTuple(self->span()))); }
DEF(date, isocalendar)(PyDate* self)
{
    int year = self->year() - (self->ordinal() < firstMondayOf(self->year())) + (self->ordinal() >= firstMondayOf(self->year() + 1));
    int days = self->ordinal() - firstMondayOf(year);
    return IsoCalendarDate___new__(TYPE(IsoCalendarDate), year, days / 7 + 1, days % 7 + 1);
}

// tzinfo and timezone

static JSValue addDelta(PyDateTime* self, JSValue delta, int factor)
{
    Moment moment = Moment::of(self);
    moment.fold = 0;
    moment.microsecond += as<PyDelta>(delta)->microseconds * factor;
    moment.second += as<PyDelta>(delta)->seconds * factor + carry(moment.microsecond, million);
    moment.minute += carry(moment.second, 60);
    moment.hour += carry(moment.minute, 60);
    TRY(moment.addDays(as<PyDelta>(delta)->days * factor + carry(moment.hour, 24)));
    return construct<PyDateTime>(typeOf(self), moment);
}
static PyDateTime* shifted(PyDateTime* self, JSValue delta, int factor)
{
    JSValue result = TRY(addDelta(self, delta, factor));
    return isDateTime(result) ? as<PyDateTime>(result) : typeError("%T() returned %T, expected datetime", self, result);
}
static PyDateTime* argumentOfFromUTC(JSValue self, JSValue time)
{
    if (!isDateTime(time))
        return typeError("fromutc: argument must be a datetime");
    return as<PyDateTime>(time)->zone == self ? as<PyDateTime>(time) : valueError("fromutc: dt.tzinfo is not self");
}

DEF(tzinfo, tzname)(JSValue, JSValue) { return notImplementedError("a tzinfo subclass must implement tzname()"); }
DEF(tzinfo, utcoffset)(JSValue, JSValue) { return notImplementedError("a tzinfo subclass must implement utcoffset()"); }
DEF(tzinfo, dst)(JSValue, JSValue) { return notImplementedError("a tzinfo subclass must implement dst()"); }
DEF(tzinfo, fromutc)(JSValue self, JSValue argument)
{
    PyDateTime* time = TRY(argumentOfFromUTC(self, argument));
    JSValue offset = TRY(utcOffset(time));
    if (isNone(offset))
        return valueError("fromutc: non-None utcoffset() result required");
    JSValue dst = TRY(offsetFrom(self, ID(dst), time));
    if (isNone(dst))
        return valueError("fromutc: non-None dst() result required");
    time = TRY(shifted(time, timedelta_nb_subtract(offset, dst), 1));
    if (forgetOnce(dst); isNone(dst = TRY(offsetFrom(self, ID(dst), time))))
        return valueError("fromutc: tz.dst() gave inconsistent results; cannot convert");
    return as<PyDelta>(dst)->total() ? addDelta(time, dst, 1) : time;
}
DEF(tzinfo, __reduce__)(JSValue self)
{
    JSValue getArguments = TRY(getOptionalAttr(self, ID(__getinitargs__)));
    JSValue arguments = getArguments ? TRY(callOnce(getArguments)) : emptyTuple();
    return tupleOf(typeOf(self), arguments, TRY(objectGetState(self)));
}

ONLY_WRITES(timezone, Nothing, ALL)
NEW(timezone)(PyType*, PyDelta* offset, StrObject name) { return newTimeZone(offset, name); }
CONSTANT(timezone, utc, utc())
CONSTANT(timezone, min, makeTimeZone(newDelta(-1, 60, 0)))
CONSTANT(timezone, max, makeTimeZone(newDelta(1, -60, 0)))
SLOT(timezone, tp_richcompare)(PyTimeZone* self, JSValue other, CompareOp op) { return (op == EQ || op == NE) && isExactly(other, TYPE(timezone)) ? timedelta_tp_richcompare(self->offset, as<PyTimeZone>(other)->offset, op) : NotImplemented; }
SLOT(timezone, tp_hash)(PyTimeZone* self) { return timedelta_tp_hash(self->offset); }
SLOT(timezone, tp_repr)(PyTimeZone* self) { return format(utc() == self ? "%s.utc" : self->name ? "%s(%R, %R)" : "%s(%R)", self, self->offset, self->name); }
SLOT(timezone, tp_str)(PyTimeZone* self)
{
    if (self->name)
        return self->name;
    StrBuilder builder;
    builder.append("UTC");
    appendOffset(builder, self->offset->total() ? self->offset.bits() : None, ":");
    return builder.finish();
}
static JSValue unlessMisused(const char* method, JSValue time, JSValue result) { return isNone(time) || isDateTime(time) ? result : typeError("%s(dt) argument must be a datetime instance or None, not %.200s", method, time); }
DEF(timezone, tzname)(PyTimeZone* self, JSValue time) { return unlessMisused("tzname", time, timezone_tp_str(self)); }
DEF(timezone, utcoffset)(PyTimeZone* self, JSValue time) { return unlessMisused("utcoffset", time, self->offset); }
DEF(timezone, dst)(JSValue, JSValue time) { return unlessMisused("dst", time, None); }
DEF(timezone, fromutc)(PyTimeZone* self, JSValue time) { return addDelta(TRY(argumentOfFromUTC(self, time)), self->offset, 1); }
DEF(timezone, __getinitargs__)(PyTimeZone* self) { return self->name ? tupleOf(self->offset, self->name) : tupleOf(self->offset); }

// time

static JSValue compareNaiveWithAware(CompareOp op, const char* what) { return op == EQ || op == NE ? pyBool(op == NE) : typeError("can't compare offset-naive and offset-aware %s", what); }

ONLY_WRITES(time_, Nothing, ALL)
NEW(time_)(PyType* type, const Args& args) { return constructFrom<PyTimeOfDay>(type, args, "time", 3, 6); }
GETTER(time_, hour)(PyTimeOfDay* self) { return pyInt(self->data[0]); }
GETTER(time_, minute)(PyTimeOfDay* self) { return pyInt(self->data[1]); }
GETTER(time_, second)(PyTimeOfDay* self) { return pyInt(self->data[2]); }
GETTER(time_, microsecond)(PyTimeOfDay* self) { return pyInt(Moment::of(self).microsecond); }
GETTER(time_, tzinfo)(PyTimeOfDay* self) { return orNone(self->zone); }
GETTER(time_, fold)(PyTimeOfDay* self) { return pyInt(self->fold); }
CONSTANT(time_, min, instantiate<PyTimeOfDay>(TYPE(time_), { }))
CONSTANT(time_, max, instantiate<PyTimeOfDay>(TYPE(time_), { 1, 1, 1, 23, 59, 59, million - 1 }))
CONSTANT(time_, resolution, newDelta(1))
CLASSMETHOD(time_, strptime)(PyType* type, StrObject string, StrObject pattern) { return callMethod(importModule(ID(_strptime)), ID(_strptime_datetime_time), type, string, pattern); }
CLASSMETHOD(time_, fromisoformat)(PyType* type, StrObject string)
{
    Moment moment;
    std::optional<int64_t> offset;
    if (auto text = utf8(string); !text || !parseTime(text->view().substr(text->view().starts_with('T')), moment, offset))
        return invalidFormat(string);
    if (moment.hour == 24)
        moment.hour = !TRY(checkMidnight(moment));
    moment.zone = offset ? TRY(newTimeZone(newDelta(*offset), { })) : None;
    return construct<PyTimeOfDay>(type, moment);
}
DEF(time_, utcoffset)(PyTimeOfDay* self) { return utcOffset(self); }
DEF(time_, dst)(PyTimeOfDay* self) { return offsetFrom(self->zone, ID(dst), None); }
DEF(time_, tzname)(PyTimeOfDay* self) { return zoneName(self->zone, None); }
SLOT(time_, tp_repr)(PyTimeOfDay* self)
{
    StrBuilder builder;
    builder.appendFormat("%s(", self);
    appendTime(builder, Moment::of(self));
    TRY(!self->zone || builder.appendFormat(", tzinfo=%R", self->zone));
    builder.append(self->fold ? ", fold=1)" : ")");
    return builder.finish();
}
SHARE(time_, date, tp_str, __format__)
USE_SLOT(time_, tp_hash, hashOf<PyTimeOfDay>)
SLOT(time_, tp_richcompare)(PyTimeOfDay* self, JSValue object, CompareOp op)
{
    auto* other = TRY_OR(return NotImplemented, isTime(object) ? as<PyTimeOfDay>(object) : nullptr);
    JSValue a = self->zone == other->zone ? None : TRY(utcOffset(self));
    JSValue b = self->zone == other->zone ? None : TRY(utcOffset(other));
    if (isSameOffset(a, b))
        return pyBool(compareWith(op, compareData(self, other), 0));
    auto inUTC = [](PyTimeOfDay* time, JSValue offset) { return microsecondsOf(time) - as<PyDelta>(offset)->total() + as<PyDelta>(offset)->microseconds; };
    return isNone(a) || isNone(b) ? compareNaiveWithAware(op, "times") : pyBool(compareWith(op, inUTC(self, a), inUTC(other, b)));
}
DEF(time_, isoformat)(PyTimeOfDay* self, const CString& timespec)
{
    StrBuilder builder;
    return finishISOFormat(builder, self, timespec.view());
}
DEF(time_, strftime)(PyTimeOfDay* self, StrObject pattern)
{
    return formatTime(Moment::of(self), pattern, tupleOf(pyInt(1900), pyInt(1), pyInt(1), pyInt(self->data[0]), pyInt(self->data[1]), pyInt(self->data[2]), pyInt(0), pyInt(1), pyInt(-1)), None);
}
DEF(time_, replace)(PyTimeOfDay* self, const Args& args)
{
    Moment moment = Moment::of(self);
    TRY_KEEPING(moment.parse("replace", args, 3, 6));
    return construct<PyTimeOfDay>(typeOf(self), moment);
}
ALIAS(time_, __replace__, time_, replace)
DEF(time_, __reduce_ex__)(PyTimeOfDay* self, int protocol) { return reduce(self, protocol); }
DEF(time_, __reduce__)(PyTimeOfDay* self) { return reduce(self, 2); }

// datetime

ONLY_WRITES(datetime, Nothing, ALL)
NEW(datetime)(PyType* type, const Args& args) { return constructFrom<PyDateTime>(type, args, "datetime", 0, 9); }
GETTER(datetime, hour)(PyDateTime* self) { return pyInt(self->data[4]); }
GETTER(datetime, minute)(PyDateTime* self) { return pyInt(self->data[5]); }
GETTER(datetime, second)(PyDateTime* self) { return pyInt(self->data[6]); }
GETTER(datetime, microsecond)(PyDateTime* self) { return pyInt(Moment::of(self).microsecond); }
GETTER(datetime, tzinfo)(PyDateTime* self) { return orNone(self->zone); }
GETTER(datetime, fold)(PyDateTime* self) { return pyInt(self->fold); }
CONSTANT(datetime, min, instantiate<PyDateTime>(TYPE(datetime), { 1 }))
CONSTANT(datetime, max, instantiate<PyDateTime>(TYPE(datetime), { maxYear, 12, 31, 23, 59, 59, million - 1 }))
CONSTANT(datetime, resolution, newDelta(1))
CLASSMETHOD(datetime, now)(PyType* type, JSValue zone) { return checkZone(zone) ? fromTimestamp(type, now(), isNone(zone), zone) : JSValue(); }
CLASSMETHOD(datetime, fromtimestamp)(PyType* type, JSValue timestamp, JSValue zone) { return checkZone(zone) ? fromTimestamp(type, TRY(splitTime(timestamp, million, Round::HalfEven)), isNone(zone), zone) : JSValue(); }
static bool warnAbout(const char* method, const char* replacement)
{
    return deprecationWarning("datetime.datetime.%s() is deprecated and scheduled for removal in a future version. Use timezone-aware objects to represent datetimes in UTC: datetime.datetime.%sdatetime.UTC).", method, replacement);
}
CLASSMETHOD(datetime, utcnow)(PyType* type) { return warnAbout("utcnow", "now(") ? fromTimestamp(type, now(), false) : JSValue(); }
CLASSMETHOD(datetime, utcfromtimestamp)(PyType* type, JSValue timestamp) { return warnAbout("utcfromtimestamp", "fromtimestamp(timestamp, ") ? fromTimestamp(type, TRY(splitTime(timestamp, million, Round::HalfEven)), false) : JSValue(); }
CLASSMETHOD(datetime, strptime)(PyType* type, StrObject string, StrObject pattern) { return callMethod(importModule(ID(_strptime)), ID(_strptime_datetime_datetime), type, string, pattern); }
CLASSMETHOD(datetime, combine)(PyType* type, PyDate* date, PyTimeOfDay* time, JSValue zone)
{
    Moment moment = Moment::ofDate(date).at(time);
    moment.zone = zone ?: moment.zone;
    return construct<PyDateTime>(type, moment);
}
CLASSMETHOD(datetime, fromisoformat)(PyType* type, StrObject string)
{
    Str characters(string.value);
    for (ssize position : { 7, 8, 10 }) {
        if (position < characters.size() && U_IS_SURROGATE(characters[position])) {
            characters = format("%UT%U", characters.substring(0, position), characters.substring(position + 1));
            break;
        }
    }
    auto text = TRY_OR(return invalidFormat(string), characters.size() < 7 ? std::nullopt : utf8(characters));
    ssize separator = findSeparator(text.view());
    Moment moment;
    std::optional<int64_t> offset;
    if (!parseDate(text, separator, moment) || (std::ssize(text.view()) > separator && !parseTime(text.view().substr(separator + 1 + U8_COUNT_TRAIL_BYTES(text.view()[separator])), moment, offset)))
        return invalidFormat(string);
    moment.zone = offset ? TRY(newTimeZone(newDelta(*offset), { })) : None;
    if (moment.hour == 24 && isValidIndex(moment.month - 1, 12) && moment.day <= daysInMonth(moment.year, moment.month)) {
        moment.hour = !TRY(checkMidnight(moment));
        if (++moment.day > daysInMonth(moment.year, moment.month))
            moment = { moment.year + moment.month / 12, moment.month % 12 + 1, 1, 0, 0, 0, 0, moment.zone };
    }
    return construct<PyDateTime>(type, moment);
}
DEF(datetime, utcoffset)(PyDateTime* self) { return utcOffset(self); }
DEF(datetime, dst)(PyDateTime* self) { return offsetFrom(self->zone, ID(dst), self); }
DEF(datetime, tzname)(PyDateTime* self) { return zoneName(self->zone, self); }
static PyDelta* difference(PyDateTime* a, PyDateTime* b)
{
    JSValue offsetOfA = a->zone == b->zone ? None : TRY(utcOffset(a));
    JSValue offsetOfB = a->zone == b->zone ? None : TRY(utcOffset(b));
    if (isNone(offsetOfA) != isNone(offsetOfB))
        return typeError("can't subtract offset-naive and offset-aware datetimes");
    return newDelta(microsecondsOf(a) - microsecondsOf(b) - (isNone(offsetOfA) ? 0 : as<PyDelta>(offsetOfA)->total() - as<PyDelta>(offsetOfB)->total()));
}
static PyDelta* sinceEpoch(PyDateTime* time) { return difference(time, as<PyDateTime>(LAZY(instantiate<PyDateTime>(TYPE(datetime), { .year = 1970, .zone = utc() })))); }
SLOT(datetime, nb_add)(JSValue a, JSValue b) { return isDelta(b) ? addDelta(as<PyDateTime>(a), b, 1) : isDelta(a) ? addDelta(as<PyDateTime>(b), a, 1) : NotImplemented; }
SLOT(datetime, nb_subtract)(JSValue a, JSValue b) { return isDelta(b) ? addDelta(as<PyDateTime>(a), b, -1) : isDateTime(a) && isDateTime(b) ? difference(as<PyDateTime>(a), as<PyDateTime>(b)) : NotImplemented; }
SLOT(datetime, tp_repr)(PyDateTime* self)
{
    StrBuilder builder;
    builder.appendFormat("%s(%d, %d, %d, ", self, self->year(), self->data[2], self->data[3]);
    appendTime(builder, Moment::of(self));
    builder.append(self->fold ? ", fold=1" : "");
    TRY(builder.appendFormat(self->zone ? ", tzinfo=%R)" : ")", self->zone));
    return builder.finish();
}
SLOT(datetime, tp_str)(JSValue self) { return callMethod(self, ID(isoformat), STR(" ")); }
USE_SLOT(datetime, tp_hash, hashOf<PyDateTime>)
SLOT(datetime, tp_richcompare)(PyDateTime* self, JSValue object, CompareOp op)
{
    auto* other = TRY_OR(return NotImplemented, isDateTime(object) ? as<PyDateTime>(object) : nullptr);
    if (self->zone == other->zone)
        return pyBool(compareWith(op, compareData(self, other), 0));
    JSValue a = TRY(utcOffset(self));
    JSValue b = TRY(utcOffset(other));
    if (isNone(a) != isNone(b))
        return compareNaiveWithAware(op, "datetimes");
    Int128 order = isSameOffset(a, b) ? compareData(self, other) : TRY(difference(self, other))->total();
    if ((op == EQ || op == NE) && !order)
        order = !isSameOffset(a, TRY(utcOffset(withFold(self, !self->fold)))) || !isSameOffset(b, TRY(utcOffset(withFold(other, !other->fold))));
    return pyBool(compareWith<Int128>(op, order, 0));
}
DEF(datetime, isoformat)(PyDateTime* self, char32_t separator, const CString& timespec)
{
    StrBuilder builder;
    builder.appendFormat("%04d-%02d-%02d", self->year(), self->data[2], self->data[3]);
    builder.append(separator);
    return finishISOFormat(builder, self, timespec.view());
}
DEF(datetime, ctime)(PyDateTime* self) { return Moment::of(self).asText(); }
DEF(datetime, replace)(PyDateTime* self, const Args& args)
{
    Moment moment = Moment::of(self);
    TRY_KEEPING(moment.parse("replace", args, 0, 9));
    return construct<PyDateTime>(typeOf(self), moment);
}
ALIAS(datetime, __replace__, datetime, replace)
static PyDateTime* movedTo(PyDateTime* unseen, JSValue zone) { return unseen->zone && isCounting(unseen) ? unseen->zone = zone, unseen : withData<PyDateTime>(typeOf(unseen), dataOf(unseen), zone, unseen->fold); }
DEF(datetime, astimezone)(PyDateTime* self, JSValue zone)
{
    TRY(checkZone(zone));
    if (self->zone == zone)
        return self;
    JSValue offset = TRY(utcOffset(self));
    if (isNone(offset)) {
        int64_t seconds = TRY(localToSeconds(Moment::of(self), self->fold));
        int64_t other = TRY(localToSeconds(Moment::of(self), !self->fold));
        offset = as<PyTimeZone>(TRY(localZoneAt((self->fold ? std::max(seconds, other) : std::min(seconds, other)) - epoch)))->offset;
    }
    PyDateTime* result = TRY(shifted(self, offset, -1));
    if (isNone(zone))
        zone = TRY(localZoneAt(TRY(Moment::of(result).seconds()) - epoch));
    return callMethod(zone, ID(fromutc), movedTo(result, zone));
}
DEF(datetime, timetuple)(PyDateTime* self)
{
    JSValue dst = TRY(datetime_dst(self));
    return Moment::of(self).timeTuple(isNone(dst) ? -1 : !!as<PyDelta>(dst)->total());
}
DEF(datetime, utctimetuple)(PyDateTime* self)
{
    JSValue offset = TRY(utcOffset(self));
    return Moment::of(isNone(offset) ? self : TRY(shifted(self, offset, -1))).timeTuple(0);
}
DEF(datetime, timestamp)(PyDateTime* self) { return self->zone ? timedelta_total_seconds(TRY(sinceEpoch(self))) : pyFloat(TRY(localToSeconds(Moment::of(self), self->fold)) - epoch + Moment::of(self).microsecond / 1e6); }
DEF(datetime, date)(PyDateTime* self) { return instantiate<PyDate>(TYPE(date), Moment::ofDate(self)); }
DEF(datetime, timetz)(PyDateTime* self) { return instantiate<PyTimeOfDay>(TYPE(time_), Moment::of(self)); }
DEF(datetime, time)(PyDateTime* self)
{
    Moment moment = Moment::of(self);
    moment.zone = None;
    return instantiate<PyTimeOfDay>(TYPE(time_), moment);
}
DEF(datetime, __reduce_ex__)(PyDateTime* self, int protocol) { return reduce(self, protocol); }
DEF(datetime, __reduce__)(PyDateTime* self) { return reduce(self, 2); }

// PyDateTime_CAPI
struct DateTimeAPI {
    struct Type : Object {
        operator PyType*() { return asType(**this); }
    };
    Object objects[6] { TYPE(date), TYPE(datetime), TYPE(time_), TYPE(timedelta), TYPE(tzinfo), utc() };
    New (*date)(int, int, int, Type) { [](int y, int m, int d, Type type) -> New { return instantiate<PyDate>(type, { y, m, d }); } };
    New (*dateTime)(int, int, int, int, int, int, int, Object, Type) { [](int y, int m, int d, int h, int n, int s, int u, Object zone, Type type) -> New { return instantiate<PyDateTime>(type, { y, m, d, h, n, s, u, *zone }); } };
    New (*time)(int, int, int, int, Object, Type) { [](int h, int n, int s, int u, Object zone, Type type) -> New { return instantiate<PyTimeOfDay>(type, { 1, 1, 1, h, n, s, u, *zone }); } };
    New (*delta)(int, int, int, int, Type) { [](int d, int s, int u, int, Type type) -> New { return newDelta(d, s, u, type); } };
    New (*timeZone)(PyDelta*, Object) { [](PyDelta* offset, Object name) -> New { return newTimeZone(offset, *name); } };
    New (*dateTimeFromTimestamp)(Type, PyTuple*, PyDict*) { [](Type type, PyTuple* args, PyDict* keywords) -> New { return apply(fromTimestamp(TYPE(datetime), type), args->span(), keywords); } };
    New (*dateFromTimestamp)(Type, PyTuple*) { [](Type type, PyTuple* args) -> New { return apply(fromTimestamp(TYPE(date), type), args->span(), nullptr); } };
    New (*dateTimeWithFold)(int, int, int, int, int, int, int, Object, int, Type) {
        [](int y, int m, int d, int h, int n, int s, int u, Object zone, int fold, Type type) -> New { return instantiate<PyDateTime>(type, { y, m, d, h, n, s, u, *zone, fold }); } };
    New (*timeWithFold)(int, int, int, int, Object, int, Type) { [](int h, int n, int s, int u, Object zone, int fold, Type type) -> New { return instantiate<PyTimeOfDay>(type, { 1, 1, 1, h, n, s, u, *zone, fold }); } };
    static JSValue fromTimestamp(PyType* owner, PyType* type) { return ty().classmethod_descriptor->tp_descr_get(owner->lookup(ID(fromtimestamp)), { }, type); }
};

PY_MODULE(_datetime, "_datetime")(PyModule* module)
{
    for (PyType* type : { TYPE(date), TYPE(datetime), TYPE(time_), TYPE(timedelta), TYPE(tzinfo), TYPE(timezone) })
        TRY(module->add(type));
    auto* capsule = as<PyCapsule>(newCapsule(nullptr, "datetime.datetime_CAPI"));
    capsule->willBeUsed = [](PyCapsule* self) {
        static DateTimeAPI api;
        self->pointer = &api;
    };
    return module->add("MINYEAR", 1) && module->add("MAXYEAR", maxYear) && module->add("UTC", utc()) && module->add("datetime_CAPI", capsule);
}

// zoneinfo

static bool parseRuleTime(const char*& p, int maxHours, int& result)
{
    int sign = *p == '-' ? -1 : 1, hours, minutes = 0, seconds = 0;
    p += *p == '-' || *p == '+';
    TRY(parseDigits(p, hours, 1, 3) && (*p != ':' || (parseDigits(++p, minutes, 2) && (*p != ':' || parseDigits(++p, seconds, 2)))));
    result = sign * (hours * 3600 + minutes * 60 + seconds);
    return hours <= maxHours;
}
static JSString* parseAbbreviation(const char*& p)
{
    bool isQuoted = *p == '<';
    const char* start = p += isQuoted;
    while (isASCIIAlpha(*p) || (isQuoted && (isASCIIDigit(*p) || *p == '+' || *p == '-')))
        ++p;
    TRY(p != start && (!isQuoted || *p++ == '>'));
    return newStr(std::string_view(start, p - isQuoted));
}
struct TransitionRule {
    bool parse(const char*& p)
    {
        kind = *p == 'M' || *p == 'J' ? *p++ : 0;
        TRY(kind == 'M' ? parseDigits(p, month, 1, 2) && *p++ == '.' && parseDigits(p, week, 1) && *p++ == '.' && parseDigits(p, day, 1) : parseDigits(p, day, 1, 3));
        TRY(*p != '/' || parseRuleTime(++p, 167, seconds));
        return kind == 'M' ? isValidIndex(month - 1, 12) && isValidIndex(week - 1, 5) && day <= 6 : day >= (kind == 'J') && day <= 365;
    }
    int64_t in(int year) const
    {
        int first = ordinalOf(year, month, 1);
        int offset = kind == 'M' ? (day - first % 7 + 7) % 7 + (week - 1) * 7 : day - 1 + (kind == 'J' && day >= 60 && isLeap(year));
        return static_cast<int64_t>(first + offset - (kind == 'M' && offset >= daysInMonth(year, month)) * 7) * secondsPerDay + seconds - epoch;
    }
    char kind { 0 };
    int month { 1 }, week { 1 }, day { 0 }, seconds { 7200 };
};

PY_STATIC(zoneInfoState, &thisFile)
enum { FindFile, Open, Common, Deltas, WeakCache, StrongCache };
static JSValue stateAt(int index) { return asTuple(zoneInfoState())->at(index); }

struct PyZoneInfo : PyObject {
    PY_CELL(PyZoneInfo, PyObject)
    PY_FIELDS(JSValue, key, JSValue, fileRepr, PyList*, kinds) // For each kind of time: the offset from UTC, that from standard time, and the name.
    enum Source : uint8_t { NoCache, Cache, File };
    bool addKind(int64_t offset, int64_t dst, JSValue name)
    {
        for (int64_t seconds : { offset, dst })
            TRY(kinds->append(TRY(asDict(stateAt(Deltas))->setDefault(pyInt(seconds), TRY(newDelta(0, static_cast<int>(seconds), 0))))));
        offsets.append(offset);
        return kinds->append(name);
    }
    bool parseRule(JSValue rule)
    {
        const char* p = TRY(isBytes(rule) ? asBytesObject(rule) : typeError("expected bytes, %.200s found", rule))->chars();
        int standardOffset, daylightOffset;
        JSString* name = TRY_OR(return valueError("Invalid STD format in %R", rule), parseAbbreviation(p));
        TRY((parseRuleTime(p, 24, standardOffset) || valueError("Invalid STD offset in %R", rule)) && addKind(-standardOffset, 0, name));
        if (!*p)
            return true;
        name = TRY_OR(return valueError("Invalid DST format in %R", rule), parseAbbreviation(p));
        daylightOffset = standardOffset - 3600;
        TRY(*p == ',' || parseRuleTime(p, 24, daylightOffset) || valueError("Invalid DST offset in %R", rule));
        for (TransitionRule* transition : { &start, &end })
            TRY((*p++ == ',' || valueError("Missing transition rules in TZ string: %R", rule)) && (transition->parse(p) || valueError("Malformed transition rule in TZ string: %R", rule)));
        return (!*p || valueError("Extraneous characters at end of TZ string: %R", rule)) && addKind(-daylightOffset, standardOffset - daylightOffset, name);
    }
    bool load(JSValue file)
    {
        PoolScope poolScope;
        auto item = [](JSValue tuple, ssize i) { return !isTuple(tuple) ? badInternalCall() : i < asTuple(tuple)->size() ? asTuple(tuple)->at(i) : indexError("tuple index out of range"); };
        JSValue data = TRY(Py::apply(TRY(callableAttr(stateAt(Common), ID(load_data))), isTuple(file) ? asTuple(file)->span() : Values(&file, 1)));
        if (!isExactTuple(data))
            return typeError("Invalid data result type: %R", data);
        JSValue rule = TRY(item(data, 5));
        TRY((isTuple(item(data, 1)) && isTuple(item(data, 2))) || badInternalCall());
        standard = asTuple(item(data, 2))->size();
        for (JSValue time : *asTuple(item(data, 1))) {
            transitions.append(TRY(toInt64(time, "long long")));
            kindAfter.append(TRY(intToSize(TRY(item(item(data, 0), kindAfter.size())))));
            TRY(isValidIndex(kindAfter.last(), standard) || valueError("Invalid transition index found while reading TZif: %zd", kindAfter.last()));
        }
        Vector<int64_t> utc, dst(FillWith { }, standard, 0);
        Vector<bool> isDST;
        for (JSValue offset : *asTuple(item(data, 2))) {
            utc.append(TRY(toInt64(offset)));
            isDST.append(TRY(isTrue(item(item(data, 3), isDST.size()))));
        }
        for (size_t i = 0; i < transitions.size(); ++i) {
            ssize kind = kindAfter[i], previous = i ? kindAfter[i - 1] : 0;
            wallTransitions[0].append(transitions[i] + std::max(utc[kind], utc[previous]));
            wallTransitions[1].append(transitions[i] + std::min(utc[kind], utc[previous]));
            if (!i || !isDST[kind] || dst[kind])
                continue;
            if (!isDST[previous])
                dst[kind] = utc[kind] - utc[previous];
            if (!dst[kind] && kind < standard - 1 && i + 1 < transitions.size() && !isDST[kindAfter[i + 1]])
                dst[kind] = utc[kind] - utc[kindAfter[i + 1]];
        }
        kinds = newList();
        for (ssize i = 0; i < standard; ++i)
            TRY(addKind(utc[i], dst[i] = dst[i] ?: isDST[i] * 3600, TRY(item(item(data, 4), i))));
        kindBefore = isDST.contains(false) ? isDST.find(false) : 0;
        ssize last = kindAfter.isEmpty() ? standard - 1 : kindAfter.last();
        TRY(TRY(isTrue(rule)) ? parseRule(rule) : standard ? addKind(utc[last], dst[last], kinds->at(last * 3 + 2)) : valueError("No time zone information found."));
        isFixed = standard <= 1 && !hasDaylightTime() && (!standard || TRY(equals(kinds->slice(0, 3), kinds->slice(3, 6))));
        return true;
    }
    bool hasDaylightTime() const { return std::ssize(offsets) > standard + 1; }
    ssize kindBetween(int64_t from, int64_t to, int64_t time) const { return standard + (from < to ? time >= from && time < to : time < to || time >= from); }
    static std::optional<int64_t> timestampOf(JSValue time)
    {
        if (isExactly(time, TYPE(datetime)))
            return as<PyDate>(time)->ordinal() * static_cast<int64_t>(secondsPerDay) + Moment::of(as<PyDateTime>(time)).secondOfDay() - epoch;
        int64_t result = TRY(toInt64(TRY(callAttr(time, ID(toordinal)))));
        for (auto [name, factor] : { std::pair { ID(hour), 24 }, { ID(minute), 60 }, { ID(second), 60 } })
            result = result * factor + TRY(toInt64(TRY(getAttr(time, name))));
        return result - epoch;
    }
    JSValue describe(JSValue time, int what)
    {
        if (isNone(time))
            return isFixed ? kinds->at(standard * 3 + what) : None;
        int64_t timestamp = TRY(timestampOf(time));
        bool fold = isDateTime(time) ? as<PyDateTime>(time)->fold : TRY(isTrue(getAttr(time, ID(fold))));
        auto& wall = wallTransitions[fold];
        ssize kind = standard;
        if (!wall.isEmpty() && timestamp <= wall.last())
            kind = timestamp < wall[0] ? kindBefore : kindAfter[std::ranges::upper_bound(wall, timestamp) - wall.begin() - 1];
        else if (int64_t shift = offsets.last() - offsets[standard]; hasDaylightTime()) {
            int year = isDateTime(time) ? as<PyDate>(time)->year() : TRY(toCInt(TRY(getAttr(time, ID(year)))));
            kind = fold == (shift >= 0) ? kindBetween(start.in(year), end.in(year) - shift, timestamp) : kindBetween(start.in(year) + shift, end.in(year), timestamp);
        }
        return kinds->at(kind * 3 + what);
    }
    Vector<int64_t> transitions, wallTransitions[2], offsets;
    Vector<ssize> kindAfter;
    ssize kindBefore { 0 };
    ssize standard { 0 }; // The kind after the last transition, followed by that of daylight saving time.
    TransitionRule start, end;
    bool isFixed { false };
    Source source { NoCache };
};

PY_TYPE(ZoneInfo, "zoneinfo.ZoneInfo", PyZoneInfo, tzinfo)
static PyZoneInfo* newZoneInfo(PyType* type, JSValue key)
{
    JSValue path = TRY(call(stateAt(FindFile), key));
    JSValue file = isNone(path) ? TRY(callAttr(stateAt(Common), ID(load_tzdata), key)) : JSValue();
    auto* zone = make<PyZoneInfo>(type);
    file = file ?: TRY(call(stateAt(Open), path, STR("rb")));
    PyException* error = zone->load(file) ? nullptr : takeError();
    if (!callAttr(file, ID(close)) || error)
        return chainError(error);
    zone->key = key;
    return zone;
}
static JSValue weakCacheOf(PyType* type) { return type == TYPE(ZoneInfo) ? stateAt(WeakCache) : getAttr(type, ID(_weak_cache)); }
static JSValue newWeakCache() { return call(importAttr(ID(weakref), ID(WeakValueDictionary))); }
static Maybe takeFromStrongCache(PyType* type, JSValue key)
{
    PyList* cache = asList(stateAt(StrongCache));
    for (ssize i = 0, mark = pool.size; type == TYPE(ZoneInfo) && i < cache->size(); ++i, drainPool(mark)) {
        if (JSValue pair = noted(cache->at(i)); TRY(equals(key, asTuple(pair)->at(0))))
            return cache->replace(i, i + 1, { }), pair;
    }
    return JSValue();
}
NEW(ZoneInfo, "(key)")(PyType* type, JSValue key)
{
    PyList* strongCache = asList(stateAt(StrongCache));
    if (JSValue pair = TRY(takeFromStrongCache(type, key)))
        return strongCache->insert(0, pair), asTuple(pair)->at(1);
    JSValue weakCache = TRY(weakCacheOf(type));
    JSValue zone = TRY(applyMethod(weakCache, ID(get), isTuple(key) ? asTuple(key)->span() : Values(&key, 1), true));
    if (isNone(zone)) {
        PyZoneInfo* created = TRY(newZoneInfo(type, key));
        created->source = PyZoneInfo::Cache;
        zone = TRY(callAttr(weakCache, ID(setdefault), key, created));
    }
    if (!isInstanceOf(zone, type))
        return runtimeError("Unexpected instance of %T in %s weak cache for key %R", zone, type->shortName(), key);
    if (type == TYPE(ZoneInfo))
        strongCache->insert(0, tupleOf(key, zone)), strongCache->resize(std::min<ssize>(strongCache->size(), 8));
    return zone;
}
MEMBER(ZoneInfo, key, key, ReadOnly | MayBeUnset)
CLASSMETHOD(ZoneInfo, from_file)(PyType* type, JSValue file, JSValue key)
{
    auto* zone = make<PyZoneInfo>(type);
    zone->fileRepr = OWN(TRY(reprObject(file)));
    TRY(zone->load(file));
    zone->source = PyZoneInfo::File;
    zone->key = key;
    return zone;
}
CLASSMETHOD(ZoneInfo, no_cache)(PyType* type, JSValue key) { return newZoneInfo(type, key); }
CLASSMETHOD(ZoneInfo, _unpickle)(PyType* type, JSValue key, Masked<uint8_t> isFromCache) { return isFromCache ? ZoneInfo___new__(type, key) : newZoneInfo(type, key); }
CLASSMETHOD(ZoneInfo, clear_cache)(PyType* type, JSValue keys)
{
    JSValue weakCache = TRY(weakCacheOf(type));
    if (isNone(keys))
        return noneIf(callAttr(weakCache, ID(clear)) && (type != TYPE(ZoneInfo) || asList(stateAt(StrongCache))->resize(0)));
    FOR_EACH(key, keys)
        TRY(SUCCEEDS(takeFromStrongCache(type, key)) && callMethod(weakCache, ID(pop), key, None));
    return None;
}
CLASSMETHOD(ZoneInfo, __init_subclass__)(PyType* type, const Args&) { return noneIf(setAttr(type, ID(_weak_cache), TRY(newWeakCache()))); }
ONLY_WRITES(ZoneInfo, Nothing, utcoffset, dst, tzname, fromutc)
DEF(ZoneInfo, utcoffset)(PyZoneInfo* self, JSValue time) { return self->describe(time, 0); }
DEF(ZoneInfo, dst)(PyZoneInfo* self, JSValue time) { return self->describe(time, 1); }
DEF(ZoneInfo, tzname)(PyZoneInfo* self, JSValue time) { return self->describe(time, 2); }
DEF(ZoneInfo, fromutc)(PyZoneInfo* self, JSValue argument)
{
    PyDateTime* time = TRY(argumentOfFromUTC(self, argument));
    int64_t timestamp = TRY(self->timestampOf(time));
    size_t passed = std::ranges::upper_bound(self->transitions, timestamp) - self->transitions.begin();
    bool followsRule = self->transitions.isEmpty() || timestamp > self->transitions.last();
    ssize kind = followsRule ? self->standard : passed ? self->kindAfter[passed - 1] : self->kindBefore;
    bool fold = false;
    if (followsRule && self->hasDaylightTime()) {
        int64_t start = self->start.in(time->year()) - self->offsets[kind], end = self->end.in(time->year()) - self->offsets.last(), shift = self->offsets.last() - self->offsets[kind];
        fold = isValidIndex(timestamp - (shift > 0 ? end : start), std::abs(shift));
        kind = self->kindBetween(start, end, timestamp);
    }
    fold |= passed && self->offsets[passed > 1 ? self->kindAfter[passed - 2] : self->kindBefore] - self->offsets[kind] > timestamp - self->transitions[passed - 1];
    JSValue result = TRY(add(time, self->kinds->at(kind * 3)));
    if (JSValue one = pyInt(1); fold)
        return isExactly(result, TYPE(datetime)) ? withFold(as<PyDateTime>(result), true) : applyMethod(result, ID(replace), { &one, 0, tupleOf(ID(fold)) });
    return result;
}
SLOT(ZoneInfo, tp_repr)(PyZoneInfo* self) { return isNone(self->key) ? format("%T.from_file(%U)", self, self->fileRepr) : format("%T(key=%R)", self, self->key); }
SLOT(ZoneInfo, tp_str)(PyZoneInfo* self) { return isNone(self->key) ? ZoneInfo_tp_repr(self) : self->key.get(); }
DEF(ZoneInfo, __reduce__)(PyZoneInfo* self)
{
    if (self->source == PyZoneInfo::File)
        return raise(TRY(importAttr(ID(pickle), ID(PicklingError))), "Cannot pickle a ZoneInfo file from a file stream.");
    return tupleOf(TRY(getAttr(self, ID(_unpickle))), tupleOf(self->key, pyInt(+self->source)));
}

PY_MODULE(_zoneinfo, "_zoneinfo")(PyModule* module)
{
    TRY(importAttr(ID(datetime), ID(datetime_CAPI)) && module->add(TYPE(ZoneInfo)));
    zoneInfoState() = tupleOf(TRY(importAttr(STR("zoneinfo._tzpath"), ID(find_tzfile))), TRY(importAttr(ID(io), ID(open))), TRY(importModule(STR("zoneinfo._common"))), newDict(), TRY(newWeakCache()), newList());
    return true;
}

#include "PyDateTime.inc"

} // namespace JSC::Py
