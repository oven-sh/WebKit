#include "config.h"
#include "Py.h"

#include <wtf/Float16.h>
#if OS(DARWIN)
#include <xlocale.h>
#endif

namespace JSC::Py {

static JSValue boxFloat(PyType* type, double value)
{
    auto* box = allocateAs<PyFloatBox>(type);
    box->value = value;
    return box;
}

JSValue pyFloatSlow(double value)
{
    uint64_t bits = std::bit_cast<uint64_t>(value);
    if (std::isnan(value))
        return bits << 1 == 0xfff0000000000000 ? fromRawDouble(bits | ++rt().lastNaNIdentity) : boxFloat(ty().float_, value);
    return fromRawDouble(isInt52(value) ? (bits & (1ULL << 63)) | (JSValue::IntegralFloatBase + static_cast<int64_t>(std::abs(value)) + 1) : bits);
}

ssize hashDouble(JSValue identity, double value)
{
    constexpr uint64_t modulus = (1ULL << 61) - 1;
    if (!std::isfinite(value))
        return std::isinf(value) ? (value > 0 ? 314159 : -314159) : *identityHash(identity);
    int exponent;
    uint64_t x = ldexp(frexp(std::abs(value), &exponent), 53);
    exponent = ((exponent - 53) % 61 + 61) % 61;
    x = ((x << exponent) & modulus) | x >> (61 - exponent);
    return value >= 0 ? x : x == 1 ? -2 : -x;
}

// Text

struct Decimal { // 0.digits * 10**point
    Decimal(std::string_view text)
    {
        size_t e = std::min(text.find('e'), text.size());
        point = std::min(text.find_first_not_of("0123456789"), e) + (e < text.size() ? atoi(std::string(text.substr(e + 1)).c_str()) : 0);
        std::ranges::copy_if(text.substr(0, e), std::back_inserter(digits), isASCIIDigit<char>);
        size_t zeros = std::min(digits.find_first_not_of('0'), digits.size());
        point -= zeros;
        digits.erase(0, zeros);
        digits.erase(digits.find_last_not_of('0') + 1);
    }
    std::string digits;
    ssize point;
};

static Decimal toDecimal(double magnitude, char format, int precision)
{
    if (format == 'r') {
        NumberToStringBuffer buffer;
        return std::string_view(WTF::numberToShortestExponentialString(magnitude, buffer));
    }
    char buffer[1500];
    precision = std::min(precision, 1100);
#if OS(DARWIN)
    return std::string_view(buffer, snprintf_l(buffer, sizeof(buffer), nullptr, format == 'f' ? "%.*f" : "%.*e", precision, magnitude));
#else
    return std::string_view(buffer, std::to_chars(buffer, std::end(buffer), magnitude, format == 'f' ? std::chars_format::fixed : std::chars_format::scientific, precision).ptr);
#endif
}

std::string doubleToString(double value, char format, int precision, int flags)
{
    bool isUpper = isASCIIUpper(format);
    format = toASCIILower(format);
    auto sign = [&](bool isNegative) { return std::string(isNegative ? "-" : flags & AlwaysSign ? "+" : ""); };
    if (!std::isfinite(value))
        return sign(value < 0) + (std::isinf(value) ? (isUpper ? "INF" : "inf") : isUpper ? "NAN" : "nan");
    precision += format == 'e' || (format == 'g' && !precision);
    auto [digits, point] = toDecimal(std::abs(value), format, precision - (format != 'f'));
    std::string result = sign(std::signbit(value) && !(digits.empty() && (flags & NoNegativeZero)));
    if (!value) {
        digits = "0";
        point = 1;
    }
    ssize length = digits.size();
    ssize end = format == 'f' ? point + precision : format == 'e' || (format == 'g' && (flags & AlternateForm)) ? precision : length;
    bool usesExponent = format == 'e' || (format != 'f' && (point <= -4 || point > (format == 'r' ? 16 : precision - !!(flags & AddDotZero))));
    int exponent = usesExponent ? std::exchange(point, 1) - 1 : 0;
    end = std::max(end, point + (!usesExponent && (flags & AddDotZero)));
    digits.append(std::max<ssize>(end - length, 0), '0');
    if (point <= 0)
        result.append("0.").append(-point, '0').append(digits);
    else
        result.append(digits, 0, point).append(1, '.').append(digits, point);
    if (result.back() == '.' && !(flags & AlternateForm))
        result.pop_back();
    if (usesExponent)
        result.append(isUpper ? "E" : "e").append(exponent < 0 ? "-" : "+").append(std::abs(exponent) < 10, '0').append(std::to_string(std::abs(exponent)));
    return result;
}

static double parseInfinityOrNaN(std::string_view text, size_t& parsedLength)
{
    double sign = text.starts_with('-') ? -1 : 1;
    bool hasSign = sign < 0 || text.starts_with('+');
    for (ASCIILiteral name : { "infinity"_s, "inf"_s, "nan"_s }) {
        if (startsWithLettersIgnoringASCIICase(StringView(byteCast<Latin1Character>(std::span(text.substr(hasSign)))), name)) {
            parsedLength = hasSign + name.length();
            return copysign(name[0] == 'n' ? NAN : INFINITY, sign);
        }
    }
    return parsedLength = 0;
}

double parseDouble(std::string_view text, size_t& parsedLength)
{
    bool hasSign = text.starts_with('-') || text.starts_with('+');
    if (text.size() <= hasSign || (!isASCIIDigit(text[hasSign]) && text[hasSign] != '.'))
        return parseInfinityOrNaN(text, parsedLength);
    double result = WTF::parseDouble(byteCast<Latin1Character>(std::span(text.substr(hasSign))), parsedLength);
    parsedLength += parsedLength && hasSign;
    return text[0] == '-' ? -result : result;
}

JSValue numberFromStringWithUnderscores(std::string_view text, const char* what, JSValue original, const ScopedLambda<JSValue(std::string_view)>& parse)
{
    if (text.find('_') >= text.find('\0'))
        return parse(text);
    std::string cleaned;
    for (size_t i = 0; i < text.size(); ++i) {
        if (!text[i] || (text[i] == '_' && !(i && i + 1 < text.size() && isASCIIDigit(text[i - 1]) && isASCIIDigit(text[i + 1]))))
            return valueError("could not convert string to %s: %R", what, original);
        if (text[i] != '_')
            cleaned += text[i];
    }
    return parse(cleaned);
}

JSValue floatFromString(JSValue object)
{
    Buffer buffer;
    if (!isStr(object) && !buffer.acquire(isByteArray(object) ? TRY(newBytes(as<PyByteArray>(object)->span())) : isBytes(object) ? TRY(newBytes(as<PyBytes>(object)->span())) : object))
        return typeError("float() argument must be a string or a real number, not '%.200s'", object);
    return numberFromStringWithUnderscores(buffer ? textOf(buffer.span()) : asciiView(digitsAndSpacesToASCII(asStr(object))), "float", object, [&](std::string_view text) {
        size_t parsedLength;
        double result = parseDouble(text = trimSpaces(text), parsedLength);
        return parsedLength && parsedLength == text.size() ? pyFloat(result) : valueError("could not convert string to float: %R", object);
    });
}

bool packFloat(double value, uint8_t* destination, int size, bool littleEndian)
{
    uint64_t bits = std::bit_cast<uint64_t>(value);
    if (size != 8) {
        int mantissaBits = size == 2 ? 10 : 23;
        uint64_t infinity = size == 2 ? 0x7c00 : 0x7f800000;
        if (std::isnan(value))
            bits = bits >> 63 << (size * 8 - 1) | infinity | (bits << 12 >> (64 - mantissaBits) ?: 1 << (mantissaBits - 1));
        else
            bits = size == 2 ? std::bit_cast<uint16_t>(Float16(value)) : std::bit_cast<uint32_t>(static_cast<float>(value));
        if ((bits & infinity) == infinity && std::isfinite(value))
            return overflowError("float too large to pack with %c format", size == 2 ? 'e' : 'f');
    }
    memcpy(destination, &bits, size);
    if (!littleEndian)
        std::reverse(destination, destination + size);
    return true;
}

double unpackFloat(const uint8_t* source, int size, bool littleEndian)
{
    uint64_t bits = 0;
    memcpy(&bits, source, size);
    if (!littleEndian)
        bits = std::byteswap(bits) >> (64 - size * 8);
    if (size == 8)
        return std::bit_cast<double>(bits);
    if (uint64_t infinity = size == 2 ? 0x7c00 : 0x7f800000; (bits & infinity) == infinity)
        return std::bit_cast<double>(bits >> (size * 8 - 1) << 63 | 0x7ffULL << 52 | bits << (size == 2 ? 42 : 29));
    return size == 2 ? static_cast<double>(std::bit_cast<Float16>(static_cast<uint16_t>(bits))) : std::bit_cast<float>(static_cast<uint32_t>(bits));
}

// float

static double errorOfSquare(double x, double square)
{
    double high = std::bit_cast<double>(std::bit_cast<uint64_t>(x) & PowerShortcut::highHalf);
    return (high * high - square) + (x - high) * (high + x);
}
double floatPower(double x, double y)
{
    auto isSafe = [](double result, double error) { return result + error * PowerShortcut::margin == result && (std::bit_cast<uint64_t>(result) >> 52) - PowerShortcut::firstExponent < PowerShortcut::exponentCount; };
    if (double square = x * x; y == 2 && (!x || isSafe(square, errorOfSquare(x, square))))
        return square;
    if (double root = y == 0.5 && x > 0 ? sqrt(x) : 0, square = root * root; root && isSafe(root, (x - square - errorOfSquare(root, square)) / (root + root)))
        return root;
    return pow(x, y);
}

double floatMod(double x, double y)
{
    double mod = fmod(x, y);
    return !mod ? copysign(0.0, y) : (y < 0) != (mod < 0) ? mod + y : mod;
}

double floatFloorDivide(double x, double y)
{
    double mod = fmod(x, y);
    double quotient = (x - mod) / y - (mod && (y < 0) != (mod < 0));
    return quotient ? floor(quotient) + (quotient - floor(quotient) > 0.5) : copysign(0.0, x / y);
}

static ALWAYS_INLINE bool toReal(JSValue value, double& result, JSValue& failure)
{
    if (value.isNumber())
        result = value.asNumber();
    else if (isFloat(value))
        result = floatValue(value);
    else if (isInt(value))
        result = TRY(intToDouble(value));
    else
        failure = NotImplemented;
    return !failure;
}
#define REAL(value) ({ double realResult = 0; if (JSValue failure; !toReal(value, realResult, failure)) return failure; realResult; })

template<bool isDivision = false> static ALWAYS_INLINE JSValue binary(JSValue v, JSValue w, const auto& operation)
{
    double a = REAL(v);
    double b = REAL(w);
    return isDivision && !b ? zeroDivisionError("division by zero") : operation(a, b);
}

static JSValue exactFloat(JSValue self) { return isExactFloat(self) ? self : pyFloat(floatValue(self)); }
static JSValue callUnless(bool isExact, PyType* type, JSValue value) { return isExact ? value : call(type, value); }

PY_TYPE(float_, "float", PyFloatBox, object)
NEW(float_)(PyType* type, JSValue x)
{
    x = TRY(x.isString() ? floatFromString(x) : toFloat(x));
    return type == ty().float_ ? x : boxFloat(type, floatValue(x));
}
ONLY_WRITES(float_, Nothing, ALL)
ONLY_WRITES(complex, Nothing, ALL)
SLOT(float_, tp_repr)(JSValue self) { return newStr(doubleToString(floatValue(self), 'r', 0, AddDotZero)); }
SLOT(float_, tp_hash)(JSValue self) { return hashDouble(self, floatValue(self)); }
SLOT(float_, tp_richcompare)(JSValue self, JSValue other, CompareOp op)
{
    double x = floatValue(self);
    if (other.isObject() && isInt(other) && std::isfinite(x) && bitLength(other) > 48 && bitLength(other) == std::ilogb(x) + 1 && (x < 0) == (compareInts(other, jsNumber(0)) < 0) && (x == std::trunc(x) || (op != EQ && op != NE)))
        return pyBool(TRY(compare(intFromDouble(x), other, x == std::trunc(x) ? op : op == LT || op == LE ? x > 0 ? LT : LE : x > 0 ? GE : GT)));
    if (other.isNumber() || !isInt(other) || bitLength(other) <= DBL_MANT_DIG)
        return pyBool(compareWith(op, x, REAL(other)));
    return pyBool(std::isfinite(x) ? compareWith(op, compareInts(intFromDouble(x), other), 0) : compareWith(op, x, 0.0));
}
SLOT(float_, nb_add)(JSValue v, JSValue w) { return binary(v, w, [](double a, double b) { return pyFloat(a + b); }); }
SLOT(float_, nb_subtract)(JSValue v, JSValue w) { return binary(v, w, [](double a, double b) { return pyFloat(a - b); }); }
SLOT(float_, nb_multiply)(JSValue v, JSValue w) { return binary(v, w, [](double a, double b) { return pyFloat(a * b); }); }
SLOT(float_, nb_true_divide)(JSValue v, JSValue w) { return binary<true>(v, w, [](double a, double b) { return pyFloat(a / b); }); }
SLOT(float_, nb_remainder)(JSValue v, JSValue w) { return binary<true>(v, w, [](double a, double b) { return pyFloat(floatMod(a, b)); }); }
SLOT(float_, nb_floor_divide)(JSValue v, JSValue w) { return binary<true>(v, w, [](double a, double b) { return pyFloat(floatFloorDivide(a, b)); }); }
SLOT(float_, nb_divmod)(JSValue v, JSValue w) { return binary<true>(v, w, [](double a, double b) { return JSValue(tupleOf(pyFloat(floatFloorDivide(a, b)), pyFloat(floatMod(a, b)))); }); }
SLOT(float_, nb_power)(JSValue v, JSValue w, JSValue modulus)
{
    if (!isNone(modulus))
        return typeError("pow() 3rd argument not allowed unless all arguments are integers");
    return binary(v, w, [&](double a, double b) -> JSValue {
        if (!b || a == 1)
            return pyFloat(1);
        if (std::isnan(a) || std::isnan(b))
            return pyFloat(std::isnan(a) ? a : b);
        if (!std::isfinite(a) || !std::isfinite(b))
            return pyFloat(pow(a, b));
        if (!a && b < 0)
            return zeroDivisionError("zero to a negative power");
        if (a < 0 && b != floor(b))
            return ty().complex->nb_power(v, w, modulus);
        double result = floatPower(a, b);
        errno = ERANGE;
        return std::isinf(result) ? raiseFromErrno(ty().OverflowError) : pyFloat(result);
    });
}
SLOT(float_, nb_negative)(JSValue self) { return pyFloat(-floatValue(self)); }
SLOT(float_, nb_absolute)(JSValue self) { return pyFloat(std::abs(floatValue(self))); }
SLOT(float_, nb_bool)(JSValue self) { return floatValue(self) != 0; }
SLOT(float_, nb_int)(JSValue self) { return intFromDouble(floatValue(self)); }
USE_SLOT(float_, nb_positive, exactFloat)
USE_SLOT(float_, nb_float, exactFloat)
GETTER(float_, real)(JSValue self) { return exactFloat(self); }
GETTER(float_, imag)(JSValue) { return pyFloat(0); }
DEF(float_, conjugate)(JSValue self) { return exactFloat(self); }
DEF(float_, is_integer)(JSValue self) { return pyBool(std::isfinite(floatValue(self)) && floor(floatValue(self)) == floatValue(self)); }
DEF(float_, __trunc__)(JSValue self) { return float__nb_int(self); }
DEF(float_, __floor__)(JSValue self) { return intFromDouble(floor(floatValue(self))); }
DEF(float_, __ceil__)(JSValue self) { return intFromDouble(ceil(floatValue(self))); }
DEF(float_, __getnewargs__)(JSValue self) { return tupleOf(pyFloat(floatValue(self))); }
DEF(float_, __format__)(JSValue self, Str spec) { return formatWith(formatFloat, self, spec); }
DEF(float_, __round__)(JSValue self, JSValue digitsObject)
{
    double x = floatValue(self);
    if (isNone(digitsObject))
        return intFromDouble(nearbyint(x));
    ssize digits = TRY(toSize(digitsObject, nullptr));
    if (!std::isfinite(x) || digits > 323 || digits < -308)
        return pyFloat(std::isfinite(x) && digits < 0 ? 0.0 * x : x);
    size_t parsedLength;
    if (digits >= 0)
        return pyFloat(parseDouble(doubleToString(x, 'f', digits, 0), parsedLength));
    JSValue unit = TRY(power(jsNumber(10), pyInt(-digits)));
    JSValue twice = add(intShiftLeft(intFromDouble(std::abs(x)), 1), jsNumber(x != trunc(x)));
    auto rounded = intToDouble(multiply(intDivmodNear(twice, intShiftLeft(unit, 1))->at(0), unit));
    return rounded ? pyFloat(copysign(*rounded, x)) : overflowError("rounded value too large to represent");
}
DEF(float_, hex)(JSValue self)
{
    double x = floatValue(self);
    if (!std::isfinite(x) || !x)
        return x ? float__tp_repr(self) : std::signbit(x) ? STR("-0x0.0p+0") : STR("0x0.0p+0");
    uint64_t bits = std::bit_cast<uint64_t>(std::abs(x));
    int exponent = std::max<int>(bits >> 52, 1) - 1023;
    return format("%s0x%d.%013xp%c%d", x < 0 ? "-" : "", !!(bits >> 52), bits << 12 >> 12, exponent < 0 ? '-' : '+', std::abs(exponent));
}
CLASSMETHOD(float_, fromhex)(PyType* type, JSValue string)
{
    if (!isStr(string))
        return typeError("bad argument type for built-in operation");
    CString owned = TRY(utf8(string));
    std::string_view text = trimSpaces(owned.view());
    const char* s = text.data();
    size_t parsedLength;
    double x = parseInfinityOrNaN(text, parsedLength);
    if (!parsedLength) {
        bool isNegative = *s == '-';
        s += *s == '-' || *s == '+';
        s += *s == '0' && toASCIILower(s[1]) == 'x' ? 2 : 0;
        uint64_t mantissa = 0;
        int64_t exponent = 0;
        bool hasDigits = false;
        for (bool isFraction = false; isASCIIHexDigit(*s) || (*s == '.' && !std::exchange(isFraction, true)); ++s) {
            if (*s == '.')
                continue;
            hasDigits = true;
            bool isFull = mantissa >> 58;
            mantissa = isFull ? mantissa | (*s != '0') : mantissa << 4 | toASCIIHexValue(*s);
            exponent += 4 * (isFull - isFraction);
        }
        if (!hasDigits || (toASCIILower(*s) == 'p' && !isASCIIDigit(s[1 + (s[1] == '-' || s[1] == '+')])))
            return valueError("invalid hexadecimal floating-point string");
        if (toASCIILower(*s) == 'p')
            exponent += std::clamp(strtoll(s + 1, const_cast<char**>(&s), 10), -(1LL << 40), 1LL << 40);
        if (int64_t excess = std::max<int64_t>(exponent + std::bit_width(mantissa), DBL_MIN_EXP) - DBL_MANT_DIG - exponent; excess > 0) {
            uint64_t half = 1ULL << std::min<int64_t>(excess - 1, 62);
            mantissa = (mantissa + ((mantissa & half) && (mantissa & (3 * half - 1)) ? half : 0)) & ~(2 * half - 1);
        }
        x = ldexp(mantissa, std::clamp<int64_t>(exponent, -5000, 5000)) * (isNegative ? -1 : 1);
        if (std::isinf(x))
            return overflowError("hexadecimal value too large to represent as a float");
    }
    return s + parsedLength == text.end() ? callUnless(type == ty().float_, type, pyFloat(x)) : valueError("invalid hexadecimal floating-point string");
}
DEF(float_, as_integer_ratio)(JSValue self)
{
    double x = floatValue(self);
    if (!std::isfinite(x))
        return std::isinf(x) ? overflowError("cannot convert Infinity to integer ratio") : valueError("cannot convert NaN to integer ratio");
    int exponent;
    for (x = frexp(x, &exponent); x != floor(x); --exponent)
        x *= 2;
    return tupleOf(intShiftLeft(intFromDouble(x), std::max(exponent, 0)), intShiftLeft(jsNumber(1), std::max(-exponent, 0)));
}
CLASSMETHOD(float_, from_number)(PyType* type, JSValue number) { return callUnless(type == ty().float_, type, isExactFloat(number) ? number : pyFloat(TRY(toDouble(number)))); }
CLASSMETHOD(float_, __getformat__)(PyType*, CString name) { return name == "double" || name == "float" ? STR("IEEE, little-endian") : valueError("__getformat__() argument 1 must be 'double' or 'float'"); }

// complex

static double unitIfInfinite(double x) { return copysign(std::isinf(x), x); }
static bool isAllNaN(Complex z) { return std::isnan(z.real()) && std::isnan(z.imag()); }
static bool hasInfinity(Complex z) { return std::isinf(z.real()) || std::isinf(z.imag()); }
static bool isFinite(Complex z) { return std::isfinite(z.real()) && std::isfinite(z.imag()); }

Complex complexProduct(Complex z, Complex w)
{
    double a = z.real(), b = z.imag(), c = w.real(), d = w.imag();
    double ac = a * c, bd = b * d, ad = a * d, bc = b * c;
    Complex result { ac - bd, ad + bc };
    if (!isAllNaN(result) || !(hasInfinity(z) || hasInfinity(w) || hasInfinity({ ac, bd }) || hasInfinity({ ad, bc })))
        return result;
    for (double* x : { &a, &b, &c, &d })
        *x = std::isnan(*x) || hasInfinity(x == &a || x == &b ? z : w) ? unitIfInfinite(*x) : *x;
    return { INFINITY * (a * c - b * d), INFINITY * (a * d + b * c) };
}

// -0.0 stands in for the terms that a real dividend does not have.
static Complex quotient(Complex a, Complex b, bool aIsReal)
{
    auto imaginaryTimes = [&](double factor) { return aIsReal ? -0.0 : a.imag() * factor; };
    Complex result { NAN, NAN };
    if (std::abs(b.real()) >= std::abs(b.imag())) {
        if (!b.real()) {
            errno = EDOM;
            return { };
        }
        double ratio = b.imag() / b.real();
        double denominator = b.real() + b.imag() * ratio;
        result = { (a.real() + imaginaryTimes(ratio)) / denominator, (aIsReal ? -a.real() * ratio : a.imag() - a.real() * ratio) / denominator };
    } else if (std::abs(b.imag()) >= std::abs(b.real())) {
        double ratio = b.real() / b.imag();
        double denominator = b.real() * ratio + b.imag();
        result = { (a.real() * ratio + imaginaryTimes(1)) / denominator, (aIsReal ? -a.real() : a.imag() * ratio - a.real()) / denominator };
    }
    if (isAllNaN(result) && !aIsReal && hasInfinity(a) && isFinite(b)) {
        double x = unitIfInfinite(a.real()), y = unitIfInfinite(a.imag());
        return { INFINITY * (x * b.real() + y * b.imag()), INFINITY * (y * b.real() - x * b.imag()) };
    }
    if (isAllNaN(result) && hasInfinity(b) && isFinite(a)) {
        double x = unitIfInfinite(b.real()), y = unitIfInfinite(b.imag());
        return { 0.0 * (a.real() * x + imaginaryTimes(y)), 0.0 * (aIsReal ? -a.real() * y : a.imag() * x - a.real() * y) };
    }
    return result;
}
Complex complexQuotient(Complex a, Complex b) { return quotient(a, b, false); }

static Complex adjustRangeError(Complex z)
{
    if (hasInfinity(z) ? !errno : errno == ERANGE)
        errno ^= ERANGE;
    return z;
}

Complex complexPower(Complex a, Complex b)
{
    if (b == 0.0)
        return 1;
    if (a == 0.0) {
        if (b.imag() || b.real() < 0)
            errno = EDOM;
        return 0;
    }
    double magnitude = hypot(a.real(), a.imag());
    double length = pow(magnitude, b.real());
    double angle = atan2(a.imag(), a.real());
    double phase = angle * b.real();
    if (b.imag()) {
        length *= exp(-angle * b.imag());
        phase += b.imag() * log(magnitude);
    }
    if (std::isinf(phase))
        errno = EDOM;
    return adjustRangeError({ length * cos(phase), length * sin(phase) });
}

double complexAbs(Complex z)
{
    double result = isFinite(z) ? hypot(z.real(), z.imag()) : hasInfinity(z) ? INFINITY : NAN;
    errno = isFinite(z) && std::isinf(result) ? ERANGE : 0;
    return result;
}

static JSValue newComplex(PyType* type, Complex value)
{
    auto* result = allocateAs<PyComplex>(type);
    result->real = value.real();
    result->imag = value.imag();
    return result;
}
JSValue newComplex(Complex value) { return newComplex(ty().complex, value); }
static Complex complexValue(JSValue value) { return as<PyComplex>(value)->value(); }

static Maybe callComplexMethod(JSValue object)
{
    PoolMark mark;
    JSValue result = TRY(applySpecial(object, ID(__complex__), { }));
    if (!result || isExactly(result, ty().complex))
        return result;
    if (!isComplex(result))
        return typeError("%T.__complex__() must return a complex, not %T", object, result);
    TRY(deprecationWarning("%T.__complex__() must return a complex, not %T.  The ability to return an instance of a strict subclass of complex is deprecated, and may be removed in a future version of Python.", object, result));
    return mark.returning(newComplex(complexValue(result)));
}

std::optional<Complex> toComplex(JSValue object)
{
    JSValue complex = isComplex(object) ? object : TRY(callComplexMethod(object));
    return complex ? complexValue(complex) : TRY(toDouble(object));
}

static JSValue parseComplex(PyType* type, std::string_view text)
{
    text = trimSpaces(text);
    if (text.size() > 1 && text.front() == '(' && text.back() == ')')
        text = trimSpaces(text.substr(1, text.size() - 2));
    size_t length;
    double real = parseDouble(text, length);
    if (length && length == text.size())
        return newComplex(type, real);
    auto hasSign = [&](size_t i) { return i < text.size() && (text[i] == '+' || text[i] == '-'); };
    if (length && hasSign(length))
        text.remove_prefix(length);
    else
        real = 0;
    double imaginary = parseDouble(text, length);
    if (!length) {
        imaginary = text.starts_with('-') ? -1 : 1;
        length = hasSign(0);
    }
    return length + 1 == text.size() && toASCIILower(text.back()) == 'j' ? newComplex(type, { real, imaginary }) : valueError("complex() arg is a malformed string");
}

static JSValue mixed(JSValue v, JSValue w, Complex (*both)(Complex, Complex), Complex (*realLeft)(double, Complex), Complex (*realRight)(Complex, double))
{
    errno = 0;
    Complex result = !isComplex(w) ? realRight(complexValue(v), REAL(w)) : isComplex(v) ? both(complexValue(v), complexValue(w)) : realLeft(REAL(v), complexValue(w));
    return errno == EDOM ? zeroDivisionError("division by zero") : newComplex(result);
}

static bool isRealNumber(JSValue value) { return typeOf(value)->nb_float || typeOf(value)->nb_index; }

PY_TYPE(complex, "complex", PyComplex, object)
MEMBER(complex, real, real)
MEMBER(complex, imag, imag)
NEW(complex)(PyType* type, const Args& args)
{
    if (args.size() == 1 && !args.keywords) {
        JSValue value = args[0];
        if (type == ty().complex && isExactly(value, type))
            return value;
        if (isStr(value))
            return numberFromStringWithUnderscores(asciiView(digitsAndSpacesToASCII(asStr(value))), "complex", value, [&](std::string_view text) { return parseComplex(type, text); });
        if (JSValue converted = TRY(callComplexMethod(value)); converted || isComplex(value))
            return newComplex(type, complexValue(converted ? converted : value));
        return isRealNumber(value) ? newComplex(type, TRY(toDouble(value))) : typeError("complex() argument must be a string or a number, not %T", value);
    }
    BIND_ARGUMENTS(values, args, "complex", 0, "real", "imag");
    JSValue original = values[0] ? values[0] : jsNumber(0);
    JSValue real = TRY(callComplexMethod(original)) ?: original;
    JSValue imaginary = values[1];
    if (!isRealNumber(real) && !isComplex(real))
        return typeError("complex() argument 'real' must be a real number, not %T", real);
    if (imaginary && !isRealNumber(imaginary) && !isComplex(imaginary))
        return typeError("complex() argument 'imag' must be a real number, not %T", imaginary);
    TRY(isRealNumber(original) || deprecationWarning("complex() argument 'real' must be a real number, not %T", original));
    Complex a = isComplex(real) ? complexValue(real) : floatValue(TRY(toFloat(real)));
    if (!imaginary)
        return newComplex(type, a);
    TRY(!isComplex(imaginary) || deprecationWarning("complex() argument 'imag' must be a real number, not %T", imaginary));
    Complex b = isComplex(imaginary) ? complexValue(imaginary) : floatValue(TRY(toFloat(imaginary)));
    return newComplex(type, { a.real() - b.imag(), isComplex(real) ? b.real() + a.imag() : b.real() });
}
SLOT(complex, tp_repr)(PyComplex* self)
{
    if (!self->real && !std::signbit(self->real))
        return format("%sj", doubleToString(self->imag, 'r', 0, 0));
    return format("(%s%sj)", doubleToString(self->real, 'r', 0, 0), doubleToString(self->imag, 'r', 0, AlwaysSign));
}
SLOT(complex, tp_hash)(PyComplex* self)
{
    ssize result = hashDouble(self, self->real) + 1000003ULL * hashDouble(self, self->imag);
    return result == -1 ? -2 : result;
}
SLOT(complex, tp_richcompare)(PyComplex* self, JSValue other, CompareOp op)
{
    if (op != EQ && op != NE)
        return NotImplemented;
    if (isInt(other))
        return self->imag ? pyBool(op == NE) : richCompare(pyFloat(self->real), other, op);
    return pyBool((self->value() == (isComplex(other) ? complexValue(other) : REAL(other))) == (op == EQ));
}
SLOT(complex, nb_add)(JSValue v, JSValue w)
{
    return mixed(v, w, [](Complex a, Complex b) { return a + b; }, [](double a, Complex b) { return Complex(a + b.real(), b.imag()); }, [](Complex a, double b) { return Complex(a.real() + b, a.imag()); });
}
SLOT(complex, nb_subtract)(JSValue v, JSValue w)
{
    return mixed(v, w, [](Complex a, Complex b) { return a - b; }, [](double a, Complex b) { return Complex(a - b.real(), -b.imag()); }, [](Complex a, double b) { return Complex(a.real() - b, a.imag()); });
}
SLOT(complex, nb_multiply)(JSValue v, JSValue w)
{
    return mixed(v, w, complexProduct, [](double a, Complex b) { return Complex(a * b.real(), a * b.imag()); }, [](Complex a, double b) { return Complex(a.real() * b, a.imag() * b); });
}
SLOT(complex, nb_true_divide)(JSValue v, JSValue w)
{
    return mixed(v, w, complexQuotient, [](double a, Complex b) { return quotient(a, b, true); }, [](Complex a, double b) { return b ? Complex(a.real() / b, a.imag() / b) : complexQuotient(a, 0); });
}
SLOT(complex, nb_power)(JSValue v, JSValue w, JSValue modulus)
{
    Complex a = isComplex(v) ? complexValue(v) : REAL(v);
    Complex b = isComplex(w) ? complexValue(w) : REAL(w);
    if (!isNone(modulus))
        return valueError("complex modulo");
    errno = 0;
    Complex result = 1;
    if (!b.imag() && b.real() == floor(b.real()) && std::abs(b.real()) <= 100) {
        for (int n = std::abs(b.real()); n; n >>= 1, a = complexProduct(a, a))
            result = n & 1 ? complexProduct(result, a) : result;
        result = adjustRangeError(b.real() > 0 ? result : complexQuotient(1, result));
    } else
        result = complexPower(a, b);
    return errno == EDOM ? zeroDivisionError("zero to a negative or complex power") : errno == ERANGE ? overflowError("complex exponentiation") : newComplex(result);
}
SLOT(complex, nb_negative)(PyComplex* self) { return newComplex(-self->value()); }
SLOT(complex, nb_positive)(PyComplex* self) { return isExactly(self, ty().complex) ? self : newComplex(self->value()); }
SLOT(complex, nb_bool)(PyComplex* self) { return self->real || self->imag; }
SLOT(complex, nb_absolute)(PyComplex* self)
{
    double result = complexAbs(self->value());
    return errno ? overflowError("absolute value too large") : pyFloat(result);
}
DEF(complex, conjugate)(PyComplex* self) { return newComplex({ self->real, -self->imag }); }
DEF(complex, __complex__)(PyComplex* self) { return complex_nb_positive(self); }
DEF(complex, __getnewargs__)(PyComplex* self) { return tupleOf(pyFloat(self->real), pyFloat(self->imag)); }
DEF(complex, __format__)(JSValue self, Str spec) { return formatWith(formatComplex, self, spec); }
CLASSMETHOD(complex, from_number)(PyType* type, JSValue number) { return callUnless(type == ty().complex, type, isExactly(number, ty().complex) ? number : newComplex(TRY(toComplex(number)))); }

#include "PyFloat.inc"

} // namespace JSC::Py
