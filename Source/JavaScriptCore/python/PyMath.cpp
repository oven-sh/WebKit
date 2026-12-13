#include "config.h"
#include "Py.h"

#include <numbers>

namespace JSC::Py {

using std::isfinite, std::isinf, std::isnan, std::numbers::pi;
constexpr double infinity = INFINITY;
static Failure domainError() { return valueError("math domain error"); }
static Failure rangeError() { return overflowError("math range error"); }
static bool addFloatConstants(PyModule* module)
{
    return module->add("pi", pyFloat(pi)) && module->add("e", pyFloat(std::numbers::e)) && module->add("tau", pyFloat(2 * pi)) && module->add("inf", pyFloat(infinity)) && module->add("nan", pyFloat(NAN));
}

// math.integer

extern const ModuleSpec integer_moduleSpec;
PY_MODULE(integer, "_math_integer")(PyModule* module)
{
    for (auto* method = integer_moduleSpec.methods; method->name; ++method)
        as<PyBuiltin>(module->dict->get(intern(method->name)))->module = STR("math.integer");
    return module->add("__name__", "math.integer");
}
DEF(integer, gcd)(Values integers)
{
    JSValue result = pyInt(0);
    for (JSValue item : integers)
        result = TRY(intGCD(result, TRY(toIndex(item))));
    return result;
}
DEF(integer, lcm)(Values integers)
{
    JSValue result = pyInt(1);
    for (JSValue item : integers)
        result = intSign(item = TRY(toIndex(item))) ? TRY(absolute(TRY(multiply(TRY(floorDivide(result, TRY(intGCD(result, item)))), item)))) : item;
    return result;
}
DEF(integer, isqrt)(JSValue n)
{
    if (intSign(n = TRY(toIndex(n))) < 0 || isSmallInt(n))
        return intSign(n) < 0 ? valueError("isqrt() argument must be nonnegative") : pyInt(static_cast<int64_t>(sqrt(smallIntValue(n))));
    JSValue root = pyInt(1);
    for (int64_t c = (bitLength(n) - 1) / 2, d = 0, s = std::bit_width<uint64_t>(c); s--;) {
        int64_t e = std::exchange(d, c >> s);
        root = TRY(add(TRY(intShiftLeft(root, d - e - 1)), TRY(floorDivide(TRY(intShiftRight(n, 2 * c - e - d + 1)), root))));
    }
    return compareInts(TRY(multiply(root, root)), n) > 0 ? subtract(root, pyInt(1)) : root;
}
static JSValue countSelections(JSValue n, int64_t k, bool ignoresOrder)
{
    if (k < 2)
        return k ? n : pyInt(1);
    if (isSmallInt(n) && k < 34) {
        int64_t result = 1, i = 0;
        while (i < k && !__builtin_mul_overflow(result, smallIntValue(n) - i, &result))
            result /= ignoresOrder ? ++i : !!++i;
        if (i == k)
            return pyInt(result);
    }
    JSValue product = TRY(multiply(TRY(countSelections(n, k / 2, ignoresOrder)), TRY(countSelections(subtract(n, pyInt(k / 2)), k - k / 2, ignoresOrder))));
    return ignoresOrder ? floorDivide(product, TRY(countSelections(pyInt(k), k / 2, true))) : product;
}
DEF(integer, factorial)(JSValue value)
{
    int overflow;
    int64_t n = TRY(toInt64(value, overflow));
    return overflow > 0 ? overflowError("factorial() argument should not exceed %ld", LONG_MAX) : n < 0 ? valueError("factorial() not defined for negative values") : countSelections(pyInt(n), n, false);
}
static JSValue select(JSValue n, JSValue k, bool ignoresOrder)
{
    TRY_KEEPING((n = toIndex(n)) && (k = toIndex(k)));
    if (intSign(n) < 0 || intSign(k) < 0)
        return valueError("%c must be a non-negative integer", intSign(n) < 0 ? 'n' : 'k');
    JSValue rest = TRY(subtract(n, k));
    auto count = int64IfFits(ignoresOrder && compareInts(rest, k) < 0 ? rest : k);
    return intSign(rest) < 0 ? pyInt(0) : count ? countSelections(n, *count, ignoresOrder) : overflowError("%s must not exceed %lld", ignoresOrder ? "min(n - k, k)" : "k", LLONG_MAX);
}
DEF(integer, perm)(JSValue n, JSValue k) { return isNone(k) ? integer_factorial(n) : select(n, k, false); }
DEF(integer, comb)(JSValue n, JSValue k) { return select(n, k, true); }

// math

PY_MODULE(math, "math")(PyModule* module)
{
    JSValue integer = TRY(importModule(ID(_math_integer)));
    addFloatConstants(module);
    for (auto* method = integer_moduleSpec.methods; method->name; ++method)
        TRY(module->add(method->name, getAttr(integer, intern(method->name))));
    return setItem(rt().modules, STR("math.integer"), integer) && module->add("integer", integer);
}

static JSValue checked(double x, double result, const char* expected = nullptr, bool mayOverflow = false)
{
    if (isfinite(result) || isnan(x) || (isinf(result) && isinf(x))) [[likely]]
        return pyFloat(result);
    return isinf(result) && (mayOverflow || !expected) ? rangeError() : valueError("expected %s, got %R", expected, pyFloat(x));
}
static JSValue checked(double x, double y, double result) { return isnan(result) && !isnan(x) && !isnan(y) ? domainError() : isinf(result) && isfinite(x) && isfinite(y) ? rangeError() : pyFloat(result); }
ONLY_WRITES(math, Nothing, ALL)
ONLY_WRITES(integer, Nothing, ALL)
ONLY_WRITES(cmath, Nothing, ALL)
ONLY_WRITES(Random, Tables, random, getrandbits)
DEF(math, acos)(double x) { return checked(x, acos(x), "a number in range from -1 up to 1"); }
DEF(math, acosh)(double x) { return checked(x, acosh(x), "argument value not less than 1"); }
DEF(math, asin)(double x) { return checked(x, asin(x), "a number in range from -1 up to 1"); }
DEF(math, asinh)(double x) { return pyFloat(asinh(x)); }
DEF(math, atan)(double x) { return pyFloat(atan(x)); }
DEF(math, atan2)(double y, double x) { return pyFloat(atan2(y, x)); }
DEF(math, atanh)(double x) { return checked(x, atanh(x), "a number between -1 and 1"); }
DEF(math, cbrt)(double x) { return pyFloat(cbrt(x)); }
DEF(math, copysign)(double x, double y) { return pyFloat(copysign(x, y)); }
DEF(math, cos)(double x) { return checked(x, cos(x), "a finite input"); }
DEF(math, cosh)(double x) { return checked(x, cosh(x)); }
DEF(math, degrees)(double x) { return pyFloat(x * (180 / pi)); }
DEF(math, erf)(double x) { return pyFloat(erf(x)); }
DEF(math, erfc)(double x) { return pyFloat(erfc(x)); }
DEF(math, exp)(double x) { return checked(x, exp(x)); }
DEF(math, exp2)(double x) { return checked(x, exp2(x)); }
DEF(math, expm1)(double x) { return checked(x, expm1(x)); }
DEF(math, fabs)(double x) { return pyFloat(fabs(x)); }
DEF(math, fmax)(double x, double y) { return pyFloat(fmax(x, y)); }
DEF(math, fmin)(double x, double y) { return pyFloat(fmin(x, y)); }
DEF(math, fmod)(double x, double y) { return checked(x, y, fmod(x, y)); }
DEF(math, isfinite)(double x) { return pyBool(isfinite(x)); }
DEF(math, isnormal)(double x) { return pyBool(std::isnormal(x)); }
DEF(math, issubnormal)(double x) { return pyBool(std::fpclassify(x) == FP_SUBNORMAL); }
DEF(math, isinf)(double x) { return pyBool(isinf(x)); }
DEF(math, isnan)(double x) { return pyBool(isnan(x)); }
DEF(math, log1p)(double x) { return checked(x, log1p(x), "argument value > -1"); }
DEF(math, pow)(double x, double y) { return !x && y < 0 && isfinite(y) ? domainError() : checked(x, y, pow(x, y)); }
DEF(math, radians)(double x) { return pyFloat(x * (pi / 180)); }
DEF(math, remainder)(double x, double y) { return checked(x, y, ::remainder(x, y)); }
DEF(math, signbit)(double x) { return pyBool(std::signbit(x)); }
DEF(math, sin)(double x) { return checked(x, sin(x), "a finite input"); }
DEF(math, sinh)(double x) { return checked(x, sinh(x)); }
DEF(math, sqrt)(double x) { return checked(x, sqrt(x), "a nonnegative input"); }
DEF(math, tan)(double x) { return checked(x, tan(x), "a finite input"); }
DEF(math, tanh)(double x) { return pyFloat(tanh(x)); }
DEF(math, ulp)(double x) { return pyFloat(!isfinite(x = fabs(x)) ? x : x == DBL_MAX ? x - nextafter(x, 0) : nextafter(x, infinity) - x); }
DEF(math, ceil)(JSValue x) { return (isUnboxedFloat(x) ? JSValue() : TRY(applySpecial(x, ID(__ceil__), { }))) ?: intFromDouble(ceil(TRY(toDouble(x)))); }
DEF(math, floor)(JSValue x) { return (isUnboxedFloat(x) ? JSValue() : TRY(applySpecial(x, ID(__floor__), { }))) ?: intFromDouble(floor(TRY(toDouble(x)))); }
DEF(math, trunc)(JSValue x) { return TRY(applySpecial(x, ID(__trunc__), { })) ?: typeError("type %.100s doesn't define __trunc__ method", x); }
DEF(math, fma)(double x, double y, double z)
{
    double result = fma(x, y, z);
    return isnan(result) && !isnan(x) && !isnan(y) && !isnan(z) ? valueError("invalid operation in fma") : isinf(result) && isfinite(x) && isfinite(y) && isfinite(z) ? overflowError("overflow in fma") : pyFloat(result);
}
DEF(math, frexp)(double x)
{
    int exponent = 0;
    x = isfinite(x) ? frexp(x, &exponent) : x;
    return tupleOf(pyFloat(x), pyInt(exponent));
}
DEF(math, ldexp)(double x, JSValue exponent) { return isInt(exponent) ? checked(x, ldexp(x, clampTo<int>(clampToInt64(exponent)))) : typeError("Expected an int as second argument to ldexp."); }
DEF(math, modf)(double x)
{
    double fraction = modf(x, &x);
    return tupleOf(pyFloat(fraction), pyFloat(x));
}
static JSValue isClose(Complex a, Complex b, double relative, double absolute)
{
    if (relative < 0 || absolute < 0)
        return valueError("tolerances must be non-negative");
    double difference = complexAbs(a - b);
    return pyBool(a == b || (!isinf(a.real()) && !isinf(a.imag()) && !isinf(b.real()) && !isinf(b.imag()) && (difference <= relative * complexAbs(b) || difference <= relative * complexAbs(a) || difference <= absolute)));
}
DEF(math, isclose)(double a, double b, double relative, double absolute) { return isClose(a, b, relative, absolute); }
DEF(math, nextafter)(double x, double y, JSValue steps)
{
    if (isNone(steps))
        return pyFloat(nextafter(x, y));
    if (intSign(steps = TRY(toIndex(steps))) <= 0 || isnan(x) || isnan(y))
        return intSign(steps) < 0 ? valueError("steps must be a non-negative integer") : pyFloat(!intSign(steps) || isnan(x) ? x : y);
    auto ordinal = [](double value) { return (std::signbit(value) ? -1 : 1) * static_cast<Int128>(std::bit_cast<int64_t>(fabs(value))); };
    Int128 count = bitLength(steps) > 64 ? UINT64_MAX : *toUInt64(steps), result = x < y ? std::min(ordinal(x) + count, ordinal(y)) : std::max(ordinal(x) - count, ordinal(y));
    return pyFloat(result == ordinal(y) ? y : copysign(std::bit_cast<double>(static_cast<int64_t>(result < 0 ? -result : result)), result ? result : x));
}

static JSValue logarithm(JSValue value, double (*function)(double))
{
    if (!isInt(value)) {
        if (auto x = toDouble(value))
            return checked(*x, function(*x), "a positive input");
        TRY_KEEPING(hasIndex(value) && swallow(ty().OverflowError) && (value = toIndex(value)));
    }
    TRY(intSign(value) > 0 || valueError("expected a positive input"));
    int64_t exponent;
    double mantissa = intFrexp(value, exponent);
    return pyFloat(exponent <= DBL_MAX_EXP ? function(ldexp(mantissa, exponent)) : fma(function(2), exponent, function(mantissa)));
}
DEF(math, log, "(x, base=<unrepresentable>, /)")(JSValue x, JSValue base) { return (x = logarithm(x, log)) && base ? trueDivide(x, TRY(logarithm(base, log))) : x; }
DEF(math, log2)(JSValue x) { return logarithm(x, log2); }
DEF(math, log10)(JSValue x) { return logarithm(x, log10); }

static double sinOfPiTimes(double x)
{
    double y = fmod(fabs(x), 2);
    int n = round(2 * y);
    return copysign(1, x) * (!n ? sin(pi * y) : n == 1 ? cos(pi * (y - 0.5)) : n == 2 ? sin(pi * (1 - y)) : n == 3 ? -cos(pi * (y - 1.5)) : sin(pi * (y - 2)));
}
constexpr double lanczosG = 6.024680040776729583740234375;
static double lanczosSum(double x)
{
    static constexpr double numerators[] = { 23531376880.410759688572007674451636754734846804940, 42919803642.649098768957899047001988850926355848959, 35711959237.355668049440185451547166705960488635843,
        17921034426.037209699919755754458931112671403265390, 6039542586.3520280050642916443072979210699388420708, 1439720407.3117216736632230727949123939715485786772, 248874557.86205415651146038641322942321632125127801,
        31426415.585400194380614231628318205362874684987640, 2876370.6289353724412254090516208496135991145378768, 186056.26539522349504029498971604569928220784236328, 8071.6720023658162106380029022722506138218516325024,
        210.82427775157934587250973392071336271166969580291, 2.5066282746310002701649081771338373386264310793408 };
    static constexpr double denominators[] = { 0, 39916800, 120543840, 150917976, 105258076, 45995730, 13339535, 2637558, 357423, 32670, 1925, 66, 1 };
    double numerator = 0, denominator = 0;
    for (int i = 0; i < 13; ++i) {
        numerator = x < 5 ? numerator * x + numerators[12 - i] : numerator / x + numerators[i];
        denominator = x < 5 ? denominator * x + denominators[12 - i] : denominator / x + denominators[i];
    }
    return numerator / denominator;
}
static double gammaOf(double x)
{
    if (isnan(x))
        return x;
    if (x == floor(x) && x <= 23)
        return x <= 0 ? NAN : x == 1 ? 1 : (x - 1) * gammaOf(x - 1);
    double a = fabs(x), y = a + (lanczosG - 0.5);
    if (a < 1e-20 || a > 200)
        return a < 1 ? 1 / x : x < 0 ? 0 / sinOfPiTimes(x) : infinity;
    double z = (a > lanczosG - 0.5 ? y - a - (lanczosG - 0.5) : y - (lanczosG - 0.5) - a) * lanczosG / y;
    double r = x < 0 ? -pi / sinOfPiTimes(a) / a * exp(y) / lanczosSum(a) : lanczosSum(a) / exp(y);
    double first = pow(y, a < 140 ? a - 0.5 : a / 2 - 0.25), second = a < 140 ? 1 : first;
    return x < 0 ? (r - z * r) / first / second : (r + z * r) * first * second;
}
static double logGammaOf(double x)
{
    double a = fabs(x);
    if (isinf(x) || (x == floor(x) && x <= 2) || a < 1e-20)
        return isinf(x) ? infinity : x != floor(x) ? -log(a) : x <= 0 ? NAN : 0;
    double r = log(lanczosSum(a)) - lanczosG + (a - 0.5) * (log(a + lanczosG - 0.5) - 1);
    return x < 0 ? 1.144729885849400174143427351353058711647 - log(fabs(sinOfPiTimes(a))) - log(a) - r : r;
}
DEF(math, gamma)(double x) { return checked(x, gammaOf(x), "a noninteger or positive integer", true); }
DEF(math, lgamma)(double x) { return checked(x, logGammaOf(x), "a noninteger or positive integer", true); }

struct DoubleLength {
    static DoubleLength sum(double a, double b)
    {
        double x = a + b, z = x - a;
        return { x, (a - (x - z)) + (b - z) };
    }
    static DoubleLength product(double a, double b) { return { a * b, fma(a, b, -(a * b)) }; }
    double high;
    double low;
};

DEF(math, fsum)(JSValue iterable)
{
    Vector<double, 32> partials;
    double specialSum = 0, infiniteSum = 0;
    FOR_EACH(item, iterable) {
        double given = TRY(toDouble(item)), x = given;
        size_t count = 0;
        for (double y : partials) {
            if (fabs(x) < fabs(y))
                std::swap(x, y);
            double high = x + y;
            if (double low = y - (high - std::exchange(x, high)))
                partials[count++] = low;
        }
        partials.shrink(isfinite(x) ? count : 0);
        if (!isfinite(x)) {
            TRY(!isfinite(given) || overflowError("intermediate overflow in fsum"));
            infiniteSum += isinf(given) ? given : 0;
            specialSum += given;
        } else if (x)
            partials.append(x);
    }
    if (specialSum)
        return isnan(infiniteSum) ? valueError("-inf + inf in fsum") : pyFloat(specialSum);
    DoubleLength total { };
    while (!partials.isEmpty() && !total.low)
        total = DoubleLength::sum(total.high, partials.takeLast());
    double rounded = total.high + total.low * 2;
    return pyFloat(!partials.isEmpty() && (total.low < 0) == (partials.last() < 0) && rounded - total.high == total.low * 2 ? rounded : total.high);
}

static double norm(std::span<double> magnitudes)
{
    double max = std::accumulate(magnitudes.begin(), magnitudes.end(), 0.0, [](double a, double b) { return b > a ? b : a; });
    if (!isinf(max) && std::ranges::any_of(magnitudes, [](double x) { return isnan(x); }))
        return NAN;
    if (isinf(max) || !max || magnitudes.size() <= 1)
        return max;
    int exponent;
    if (frexp(max, &exponent); exponent < -1023) {
        for (double& x : magnitudes)
            x /= DBL_MIN;
        return DBL_MIN * norm(magnitudes);
    }
    double scale = ldexp(1, -exponent), sum = 1, productError = 0, sumError = 0;
    auto accumulate = [&](double a, double b) {
        auto product = DoubleLength::product(a, b);
        double previous = std::exchange(sum, sum + product.high);
        productError += product.low;
        sumError += (previous - sum) + product.high;
        return sum - 1 + (productError + sumError);
    };
    for (double x : magnitudes)
        max = accumulate(x * scale, x * scale);
    return (sqrt(max) + accumulate(-sqrt(max), sqrt(max)) / (2 * sqrt(max))) / scale;
}
DEF(math, hypot)(Values coordinates)
{
    Vector<double, 16> magnitudes;
    for (JSValue item : coordinates)
        magnitudes.append(fabs(TRY(toDouble(item))));
    return pyFloat(norm(magnitudes.mutableSpan()));
}
DEF(math, dist)(JSValue p, JSValue q)
{
    auto letGo = makeScopeExit([&] { letGoInOrder({ { p, q } }); });
    TRY_KEEPING((isTuple(p) || (p = toTuple(p))) && (isTuple(q) || (q = toTuple(q))) && (asTuple(p)->size() == asTuple(q)->size() || valueError("both points must have the same number of dimensions")));
    Vector<double, 16> magnitudes;
    for (ssize i = 0; i < asTuple(p)->size(); ++i)
        magnitudes.append(fabs(TRY(toDouble(asTuple(p)->at(i))) - TRY(toDouble(asTuple(q)->at(i)))));
    return pyFloat(norm(magnitudes.mutableSpan()));
}
DEF(math, prod)(JSValue iterable, JSValue result)
{
    for (Iteration items = TRY(Iteration::of(iterable)); JSValue item = TRY_KEEPING(items.next(result));)
        result = TRY(multiply(result, item));
    return result;
}
DEF(math, sumprod)(JSValue p, JSValue q)
{
    Iteration left = TRY(Iteration::untilReturn(p)), right = TRY(Iteration::untilReturn(q));
    Held<> term, b, a, total;
    auto letGo = makeScopeExit([&] { letGoInOrder({ { left.object(), right.object() } }); });
    enum { Ints, Floats, Anything } mode = Ints;
    double high = 0, low = 0, tiny = 0;
    auto asDouble = [](JSValue x) { return isExactFloat(x) ? floatValue(x) : isExactInt(x) || x.isBoolean() ? TRY_OR(return (clearError(), infinity), intToDouble(x)) : infinity; };
    for (total = pyInt(0);; a.clear(), b.clear(), term.clear()) {
        a = OWN(TRY(left.next())), b = OWN(TRY(right.next()));
        TRY(!a == !b || valueError("Inputs are not the same length"));
        if (a && mode != Anything && (isExactFloat(a) || isExactFloat(b))) {
            auto product = DoubleLength::product(asDouble(a), asDouble(b)), sum = DoubleLength::sum(high, product.high), first = DoubleLength::sum(low, product.low), second = DoubleLength::sum(first.high, sum.low);
            if (isfinite(sum.high)) {
                std::tie(mode, high, low, tiny) = std::tuple { Floats, sum.high, second.high, tiny + first.low + second.low };
                continue;
            }
        }
        if (auto last = DoubleLength::sum(low, high); mode == Floats)
            total = OWN(TRY(add(total, pyFloat(tiny + last.low + last.high))));
        if (!a)
            return total.take();
        term = OWN(TRY(multiply(a, b)));
        total = OWN(TRY(add(total, term)));
        if (mode != Ints || !std::ranges::all_of(std::array<JSValue, 4> { a, b, term, total }, [](JSValue x) { return isExactInt(x) && int64IfFits(x); }))
            mode = Anything;
    }
}

// cmath

struct ComplexResult : Complex {
    using Complex::Complex;
    ComplexResult(Complex value, bool isOutsideDomain = false) : Complex(value), error(isOutsideDomain ? domainError : nullptr) { }
    static ComplexResult unlessInfinite(double x, double y) { return ComplexResult(x, y).with(isinf(x) || isinf(y) ? rangeError : nullptr); }
    ComplexResult with(Failure (*other)()) { return error = other, *this; }
    operator JSValue() const { return error ? error() : newComplex(*this); }
    Failure (*error)() { nullptr };
};
static bool isFinite(Complex z) { return isfinite(z.real()) && isfinite(z.imag()); }
// The table has two letters for each combination of -inf, negative, -0, 0, positive, inf and nan. Lower case is negative.
static Complex specialValue(const char* table, Complex z)
{
    auto kind = [](double x) { return isnan(x) ? 6 : std::signbit(x) ? 2 - !!x - isinf(x) : 3 + !!x + isinf(x); };
    auto value = [](char c) { return copysign(c == 'N' ? NAN : (c | 32) == 'i' ? infinity : (c | 32) == 'z' ? 0 : (c | 32) == 'u' ? 1 : ((c | 32) - 'a' + 1) * 0.25 * pi, 'Z' - c); };
    table += (kind(z.real()) * 7 + kind(z.imag())) * 2;
    return { value(table[0]), value(table[1]) };
}
static bool pointsToInfinity(Complex z) { return isinf(z.real()) && isfinite(z.imag()) && z.imag(); }
constexpr double largeDouble = DBL_MAX / 4;
static bool isLarge(Complex z) { return fabs(z.real()) > largeDouble || fabs(z.imag()) > largeDouble; }
static double logOfTwice(Complex z) { return log(hypot(z.real() / 2, z.imag() / 2)) + std::numbers::ln2 * 2; }
static ComplexResult rotated(ComplexResult (*function)(Complex), Complex z)
{
    ComplexResult result = function({ -z.imag(), z.real() });
    return ComplexResult(result.imag(), -result.real()).with(result.error);
}

static Complex squareRoot(double x, double y)
{
    if (!isfinite(x) || !isfinite(y) || (!x && !y))
        return specialValue("IiZiZiZIZIIINIIiNNNNNNNNIINNIiNNZzZZNNIINNIiNNZzZZNNIINNIiNNNNNNNNIINNIiIzIzIZIZIIINIiNNNNNNNNIINN", { x, y });
    double ax = fabs(x), ay = fabs(y), s = ax < DBL_MIN && ay < DBL_MIN ? ldexp(sqrt(ldexp(ax, 53) + hypot(ldexp(ax, 53), ldexp(ay, 53))), -27) : 2 * sqrt(ax / 8 + hypot(ax / 8, ay / 8)), d = ay / (2 * s);
    return x >= 0 ? Complex(s, copysign(d, y)) : Complex(d, copysign(s, y));
}
static ComplexResult inverseSinh(Complex z)
{
    if (!isFinite(z) || isLarge(z))
        return isFinite(z) ? Complex(copysign(logOfTwice(z), z.real()), atan2(z.imag(), fabs(z.real()))) : specialValue("iaiziziZiZiAiNibNNNNNNNNiBNNibNNzzzZNNiBNNIbNNZzZZNNIBNNIbNNNNNNNNIBNNIaIzIzIZIZIAININNNNzNZNNINNN", z);
    Complex a = squareRoot(1 + z.imag(), -z.real()), b = squareRoot(1 - z.imag(), z.real());
    return { asinh(a.real() * b.imag() - b.real() * a.imag()), atan2(z.imag(), a.real() * b.real() - a.imag() * b.imag()) };
}
static ComplexResult inverseTanh(Complex z)
{
    double x = z.real(), y = z.imag(), ay = fabs(y);
    if (!isFinite(z))
        return specialValue("zbzbzbzBzBzBzNzbNNNNNNNNzBNNzbNNzzzZNNzBzNZbNNZzZZNNZBZNZbNNNNNNNNZBNNZbZbZbZBZBZBZNZbNNNNNNNNZBNN", z);
    if (x < 0)
        return { -inverseTanh(-z), x == -1 && !y };
    if (x > sqrt(largeDouble) || ay > sqrt(largeDouble))
        return { x / 4 / hypot(x / 2, y / 2) / hypot(x / 2, y / 2), copysign(pi / 2, y) };
    if (x == 1 && ay < sqrt(DBL_MIN))
        return { Complex(-log(sqrt(ay) / sqrt(hypot(ay, 2))), copysign(atan2(2, -ay) / 2, y)), !y };
    return { log1p(4 * x / ((1 - x) * (1 - x) + ay * ay)) / 4, -atan2(-2 * y, (1 - x) * (1 + x) - ay * ay) / 2 };
}
static ComplexResult exponential(Complex z, double (*realFactor)(double), double (*imagFactor)(double), const char* table, bool isOutsideDomain)
{
    double x = z.real(), y = z.imag();
    if (!isFinite(z))
        return { pointsToInfinity(z) ? Complex(cos(y) * realFactor(x), sin(y) * imagFactor(x)) : specialValue(table, z), isOutsideDomain };
    if ((realFactor == imagFactor ? x : fabs(x)) > log(largeDouble))
        return ComplexResult::unlessInfinite(cos(y) * realFactor(x - copysign(1, x)) * std::numbers::e, sin(y) * imagFactor(x - copysign(1, x)) * std::numbers::e);
    return { cos(y) * realFactor(x), sin(y) * imagFactor(x) };
}
static ComplexResult complexSinh(Complex z) { return exponential(z, sinh, cosh, "INNNiziZNNININNNNNNNNNNNNNNNZNNNzzzZNNZNZNZNNNZzZZNNZNZNNNNNNNNNNNNNNNINNNIzIZNNININNNNNNzNZNNNNNN", isinf(z.imag()) && !isnan(z.real())); }
static ComplexResult complexTanh(Complex z)
{
    double x = z.real(), y = z.imag();
    if (!isFinite(z) && !pointsToInfinity(z))
        return { specialValue("uZNNuzuZNNuZuZNNNNNNNNNNNNNNzNNNzzzZNNzNzNZNNNZzZZNNZNZNNNNNNNNNNNNNNNUZNNUzUZNNUZUZNNNNNzNZNNNNNN", z), isinf(y) && isfinite(x) };
    if (fabs(x) > log(largeDouble))
        return { copysign(1, x), 4 * sin(y) * cos(y) * exp(-2 * fabs(x)) };
    double tx = tanh(x), ty = tan(y), cx = 1 / cosh(x), denominator = 1 + (tx * ty) * (tx * ty);
    return { tx * (1 + ty * ty) / denominator, ty / denominator * cx * cx };
}
static ComplexResult complexLog(Complex z)
{
    if (!isFinite(z) || z == 0.0)
        return { specialValue("IcIdIdIDIDICINIbNNNNNNNNIBNNIbNNidiDNNIBNNIbNNiziZNNIBNNIbNNNNNNNNIBNNIaIzIzIZIZIAININNNNNNNNNINNN", z), z == 0.0 };
    auto [smaller, larger] = std::minmax({ fabs(z.real()), fabs(z.imag()) });
    double h = hypot(larger, smaller);
    return { larger > largeDouble ? log(hypot(larger / 2, smaller / 2)) + std::numbers::ln2 : larger < DBL_MIN ? log(hypot(ldexp(larger, 53), ldexp(smaller, 53))) - 53 * std::numbers::ln2
        : h >= 0.71 && h <= 1.73 ? log1p((larger - 1) * (larger + 1) + smaller * smaller) / 2 : log(h), atan2(z.imag(), z.real()) };
}

PY_MODULE(cmath, "cmath")(PyModule* module) { return addFloatConstants(module) && module->add("infj", newComplex({ 0, infinity })) && module->add("nanj", newComplex({ 0, NAN })); }
DEF(cmath, acos)(Complex z)
{
    if (!isFinite(z) || isLarge(z))
        return newComplex(isFinite(z) ? Complex(atan2(fabs(z.imag()), z.real()), -copysign(logOfTwice(z), z.imag())) : specialValue("CIDIDIDiDiCiNIBINNNNNNNNBiNNBINNBZBzNNBiBNBINNBZBzNNBiBNBINNNNNNNNBiNNAIZIZIZiZiAiNININNNNNNNNNiNN", z));
    Complex a = squareRoot(1 - z.real(), -z.imag()), b = squareRoot(1 + z.real(), z.imag());
    return newComplex({ 2 * atan2(a.real(), b.real()), asinh(b.real() * a.imag() - b.imag() * a.real()) });
}
DEF(cmath, acosh)(Complex z)
{
    if (!isFinite(z) || isLarge(z))
        return newComplex(isFinite(z) ? Complex(logOfTwice(z), atan2(z.imag(), z.real())) : specialValue("IcIdIdIDIDICINIbNNNNNNNNIBNNIbNNZbZBNNIBNBIbNNZbZBNNIBNBIbNNNNNNNNIBNNIaIzIzIZIZIAININNNNNNNNNINNN", z));
    Complex a = squareRoot(z.real() - 1, z.imag()), b = squareRoot(z.real() + 1, z.imag());
    return newComplex({ asinh(a.real() * b.real() + a.imag() * b.imag()), 2 * atan2(a.imag(), b.real()) });
}
DEF(cmath, asin)(Complex z) { return rotated(inverseSinh, z); }
DEF(cmath, asinh)(Complex z) { return inverseSinh(z); }
DEF(cmath, atan)(Complex z) { return rotated(inverseTanh, z); }
DEF(cmath, atanh)(Complex z) { return inverseTanh(z); }
DEF(cmath, cosh)(Complex z) { return exponential(z, cosh, sinh, "INNNIZIzNNININNNNNNNNNNNNNNNNZNNUZUzNNNZNZNZNNUzUZNNNZNZNNNNNNNNNNNNNNINNNIzIZNNININNNNNNZNZNNNNNN", isinf(z.imag()) && !isnan(z.real())); }
DEF(cmath, cos)(Complex z) { return cmath_cosh({ -z.imag(), z.real() }); }
DEF(cmath, exp)(Complex z) { return exponential(z, exp, exp, "ZZNNZzZZNNZZZZNNNNNNNNNNNNNNNNNNUzUZNNNNNNNNNNUzUZNNNNNNNNNNNNNNNNNNNNINNNIzIZNNININNNNNNzNZNNNNNN", isinf(z.imag()) && z.real() > -infinity); }
DEF(cmath, isclose)(Complex a, Complex b, double relative, double absolute) { return isClose(a, b, relative, absolute); }
DEF(cmath, isfinite)(Complex z) { return pyBool(isFinite(z)); }
DEF(cmath, isinf)(Complex z) { return pyBool(isinf(z.real()) || isinf(z.imag())); }
DEF(cmath, isnan)(Complex z) { return pyBool(isnan(z.real()) || isnan(z.imag())); }
DEF(cmath, log)(Complex z, Opt<Complex> base) { return base ? ComplexResult(complexQuotient(complexLog(z), complexLog(*base)), *base == 0.0 || *base == 1.0) : complexLog(z); }
DEF(cmath, log10)(Complex z) { return ComplexResult(complexLog(z) / std::numbers::ln10, z == 0.0); }
DEF(cmath, phase)(Complex z) { return pyFloat(atan2(z.imag(), z.real())); }
DEF(cmath, polar)(Complex z) { return isFinite(z) && isinf(complexAbs(z)) ? rangeError() : tupleOf(pyFloat(complexAbs(z)), cmath_phase(z)); }
DEF(cmath, rect)(double r, double phi)
{
    return isFinite({ r, phi }) || pointsToInfinity({ r, phi }) ? ComplexResult(r * cos(phi), r * sin(phi)) : ComplexResult(specialValue("INNNiZizNNININNNNNNNNNNNNNNNZZNNzZzzNNZZZZZZNNZzZZNNZZZZNNNNNNNNNNNNNNINNNIzIZNNININNNNNNZNZNNNNNN", { r, phi }), r && !isnan(r) && isinf(phi));
}
DEF(cmath, sin)(Complex z) { return rotated(complexSinh, z); }
DEF(cmath, sinh)(Complex z) { return complexSinh(z); }
DEF(cmath, sqrt)(Complex z) { return newComplex(squareRoot(z.real(), z.imag())); }
DEF(cmath, tan)(Complex z) { return rotated(complexTanh, z); }
DEF(cmath, tanh)(Complex z) { return complexTanh(z); }

// _statistics

PY_MODULE(statistics, "_statistics")(PyModule*) { return true; }
DEF(statistics, _normal_dist_inv_cdf)(double p, double mu, double sigma)
{
    static constexpr double coefficients[][8] = {
        { 2.5090809287301226727e+3, 3.3430575583588128105e+4, 6.7265770927008700853e+4, 4.5921953931549871457e+4, 1.3731693765509461125e+4, 1.9715909503065514427e+3, 1.3314166789178437745e+2, 3.3871328727963666080e+0 },
        { 5.2264952788528545610e+3, 2.8729085735721942674e+4, 3.9307895800092710610e+4, 2.1213794301586595867e+4, 5.3941960214247511077e+3, 6.8718700749205790830e+2, 4.2313330701600911252e+1, 1.0 },
        { 7.74545014278341407640e-4, 2.27238449892691845833e-2, 2.41780725177450611770e-1, 1.27045825245236838258e+0, 3.64784832476320460504e+0, 5.76949722146069140550e+0, 4.63033784615654529590e+0, 1.42343711074968357734e+0 },
        { 1.05075007164441684324e-9, 5.47593808499534494600e-4, 1.51986665636164571966e-2, 1.48103976427480074590e-1, 6.89767334985100004550e-1, 1.67638483018380384940e+0, 2.05319162663775882187e+0, 1.0 },
        { 2.01033439929228813265e-7, 2.71155556874348757815e-5, 1.24266094738807843860e-3, 2.65321895265761230930e-2, 2.96560571828504891230e-1, 1.78482653991729133580e+0, 5.46378491116411436990e+0, 6.65790464350110377720e+0 },
        { 2.04426310338993978564e-15, 1.42151175831644588870e-7, 1.84631831751005468180e-5, 7.86869131145613259100e-4, 1.48753612908506148525e-2, 1.36929880922735805310e-1, 5.99832206555887937690e-1, 1.0 } };
    if (p <= 0 || p >= 1)
        return valueError("inv_cdf undefined for these parameters");
    double q = p - 0.5, r = sqrt(-log(q <= 0 ? p : 1 - p));
    int range = fabs(q) <= 0.425 ? 0 : r <= 5 ? 1 : 2;
    r = !range ? 0.180625 - q * q : r - (range == 1 ? 1.6 : 5);
    auto polynomial = [&](auto& row) { return std::accumulate(row, row + 8, 0.0, [&](double sum, double c) { return sum * r + c; }); };
    return pyFloat(mu + polynomial(coefficients[range * 2]) * (range ? copysign(1, q) : q) / polynomial(coefficients[range * 2 + 1]) * sigma);
}

// _random

struct PyRandom : PyObject {
    PY_CELL(PyRandom, PyObject)
    static constexpr int size = 624;
    uint32_t next()
    {
        for (int i = index < size ? size : index = 0; i < size; ++i) {
            uint32_t y = (state[i] & 0x80000000) | (state[(i + 1) % size] & 0x7fffffff);
            state[i] = state[(i + 397) % size] ^ (y >> 1) ^ (y & 1 ? 0x9908b0df : 0);
        }
        uint32_t y = state[index++];
        y ^= y >> 11;
        y ^= y << 7 & 0x9d2c5680;
        y ^= y << 15 & 0xefc60000;
        return y ^ y >> 18;
    }
    int index { 0 };
    std::array<uint32_t, size> state { };
};
PY_TYPE(Random, "_random.Random", PyRandom, object)
PY_MODULE(random, "_random")(PyModule* module) { return module->add(TYPE(Random)); }
INIT(Random, "(seed=None, /)")(PyRandom* self, JSValue seed)
{
    JSValue number = isNone(seed) ? JSValue() : isInt(seed) ? absolute(exactInt(seed)) : pyInt(static_cast<size_t>(TRY(hash(seed))));
    Vector<uint32_t> key(number ? std::max<int64_t>((bitLength(number) + 31) / 32, 1) : PyRandom::size);
    TRY(number ? intToByteArray(number, asMutableByteSpan(key.mutableSpan()), true, false) : fillRandom(asMutableByteSpan(key.mutableSpan())));
    auto& state = self->state;
    auto previous = [&](size_t i) { return state[i - 1] ^ state[i - 1] >> 30; };
    state[0] = 19650218;
    for (size_t i = 1; i < state.size(); ++i)
        state[i] = 1812433253 * previous(i) + i;
    for (size_t k = 0, i = 1, count = std::max(state.size(), key.size()); k < count + state.size() - 1; ++k, i = i % (state.size() - 1) + 1) {
        state[i] = k < count ? (state[i] ^ previous(i) * 1664525) + key[k % key.size()] + k % key.size() : (state[i] ^ previous(i) * 1566083941) - i;
        state[0] = state.back();
    }
    state[0] = 0x80000000;
    return self->index = PyRandom::size;
}
DEF(Random, seed)(PyRandom* self, JSValue seed) { return noneIf(Random___init__(self, seed)); }
DEF(Random, random)(PyRandom* self)
{
    uint64_t high = self->next() >> 5;
    return pyFloat((high << 26 | self->next() >> 6) * 0x1p-53);
}
DEF(Random, getstate)(PyRandom* self)
{
    PyTuple* result = newTuple(PyRandom::size + 1);
    *std::ranges::transform(self->state, result->data(), pyInt<uint32_t>).out = pyInt(self->index);
    return result;
}
DEF(Random, setstate)(PyRandom* self, JSValue value)
{
    if (!isTuple(value) || asTuple(value)->size() != PyRandom::size + 1)
        return isTuple(value) ? valueError("state vector is the wrong size") : typeError("state vector must be a tuple");
    auto state = self->state;
    for (int i = 0; i < PyRandom::size; ++i)
        state[i] = TRY(toUInt64(asTuple(value)->at(i)));
    int64_t index = TRY(toInt64(asTuple(value)->at(PyRandom::size)));
    TRY(isValidIndex(index, PyRandom::size + 1) || valueError("invalid state"));
    self->index = index;
    self->state = state;
    return None;
}
DEF(Random, getrandbits)(PyRandom* self, JSValue count)
{
    uint64_t bits = TRY(toUnsignedArgument(count, "uint64_t"));
    if (bits <= 32)
        return pyInt(bits ? self->next() >> (32 - bits) : 0);
    PyBytes* words = TRY(newBytes(((bits - 1) / 32 + 1) * 4));
    for (auto* word = reinterpret_cast<uint32_t*>(words->data()); bits; bits -= std::min<uint64_t>(bits, 32))
        *word++ = self->next() >> (bits < 32 ? 32 - bits : 0);
    return intFromByteArray(words->span(), true, false);
}

#include "PyMath.inc"

} // namespace JSC::Py
