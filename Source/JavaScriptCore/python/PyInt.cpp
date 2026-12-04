#include "config.h"
#include "Py.h"

#include "NumberPrototype.h"

namespace JSC::Py {

using Digits = std::span<const uint64_t>;
static Digits digitsOf(const JSBigInt* value) { return value->digits(); }

// A small int or a JSBigInt.
static ALWAYS_INLINE JSValue unboxed(JSValue value)
{
    if (value.isCell())
        return value.asCell()->isHeapBigInt() ? value : as<PyBox>(value)->value.get();
    return value.isNumber() ? value : jsNumber(value.isTrue());
}

// For a magnitude of at most 64 bits.
static ALWAYS_INLINE bool toWide(JSValue value, Int128& result)
{
    value = unboxed(value);
    if (!value.isCell()) {
        result = smallIntValue(value);
        return true;
    }
    Digits digits = digitsOf(as<JSBigInt>(value));
    if (digits.size() > 1)
        return false;
    result = digits.empty() ? 0 : digits[0];
    if (as<JSBigInt>(value)->sign())
        result = -result;
    return true;
}

JSValue pyIntSlow(Int128 value)
{
    if (value < minInt52 || value > maxInt52)
        return JSBigInt::createFrom(global(), value);
    int64_t small = value;
    return std::in_range<int32_t>(small) ? jsNumber(static_cast<int32_t>(small)) : jsDoubleNumber(small);
}

JSValue exactInt(JSValue value)
{
    if (value.isInt32())
        return value;
    Int128 wide;
    return toWide(value, wide) && wide >= minInt52 && wide <= maxInt52 ? pyIntSlow(wide) : unboxed(value);
}

JSValue intFromBigInt(JSValue value)
{
    if (value) [[likely]]
        return exactInt(value);
    if (vm().hasPendingTerminationException())
        return { };
    clearError();
    return memoryError();
}

static JSValue intFromDigits(Digits digits, bool isNegative) { return intFromBigInt(JSBigInt::tryCreateFromWords(vm(), digits, isNegative)); }

JSBigInt* toBigInt(JSValue value)
{
    value = unboxed(value);
    return value.isCell() ? as<JSBigInt>(value) : JSBigInt::createFrom(global(), smallIntValue(value));
}

std::optional<int64_t> int64IfFits(JSValue value)
{
    Int128 wide;
    TRY(toWide(value, wide) && wide == static_cast<int64_t>(wide));
    return wide;
}

int intSign(JSValue value)
{
    Int128 wide;
    return toWide(value, wide) ? (wide > 0) - (wide < 0) : toBigInt(value)->sign() ? -1 : 1;
}

int64_t clampToInt64(JSValue value) { return int64IfFits(value).value_or(intSign(value) < 0 ? ssizeMin : ssizeMax); }

struct Magnitude {
    Magnitude(JSValue value)
    {
        Int128 wide;
        if (toWide(value, wide)) {
            isNegative = wide < 0;
            single = isNegative ? -wide : wide;
            digits = { &single, !!single };
        } else {
            isNegative = toBigInt(value)->sign();
            digits = digitsOf(toBigInt(value));
        }
    }
    int64_t bitLength() const { return digits.empty() ? 0 : digits.size() * 64 - std::countl_zero(digits.back()); }
    bool bit(int64_t i) const { return digits[i / 64] >> (i % 64) & 1; }
    uint64_t single;
    Digits digits;
    bool isNegative;
};

int64_t bitLength(JSValue value) { return Magnitude(value).bitLength(); }

int compareInts(JSValue a, JSValue b)
{
    if (a.isInt32() && b.isInt32())
        return (a.asInt32() > b.asInt32()) - (a.asInt32() < b.asInt32());
    Int128 x, y;
    bool aIsWide = toWide(a, x);
    bool bIsWide = toWide(b, y);
    if (aIsWide || bIsWide)
        return aIsWide && bIsWide ? (x > y) - (x < y) : aIsWide ? -intSign(b) : intSign(a);
    auto result = JSBigInt::compare(toBigInt(a), toBigInt(b));
    return (result == JSBigInt::ComparisonResult::GreaterThan) - (result == JSBigInt::ComparisonResult::LessThan);
}

ssize hashInt(JSValue value)
{
    constexpr uint64_t modulus = (1ULL << 61) - 1;
    Magnitude magnitude(value);
    uint64_t result = 0;
    for (uint64_t digit : magnitude.digits | std::views::reverse)
        result = (((result << 3) & modulus) + (result >> 58) + (digit & modulus) + (digit >> 61)) % modulus;
    return !magnitude.isNegative ? result : result == 1 ? -2 : -result;
}

std::optional<double> intToDouble(JSValue value)
{
    value = unboxed(value);
    double result = value.isCell() ? JSBigInt::toNumberHeap(as<JSBigInt>(value)).asNumber() : smallIntValue(value);
    return std::isinf(result) ? overflowError("int too large to convert to float") : std::optional(result);
}

double intFrexp(JSValue value, int64_t& exponent)
{
    Magnitude magnitude(value);
    if (!(exponent = magnitude.bitLength()))
        return 0;
    Digits digits = magnitude.digits;
    UInt128 top = static_cast<UInt128>(digits.back()) << 64;
    if (digits.size() > 1)
        top |= digits[digits.size() - 2] | std::ranges::any_of(digits.first(digits.size() - 2), std::identity());
    int topExponent;
    double result = frexp(static_cast<double>(top), &topExponent);
    exponent = topExponent + (std::ssize(digits) - 2) * 64;
    return magnitude.isNegative ? -result : result;
}

JSValue intFromDouble(double value)
{
    if (std::abs(value) < 0x1p63)
        return pyInt(static_cast<int64_t>(value));
    if (std::isinf(value))
        return overflowError("cannot convert float infinity to integer");
    return std::isnan(value) ? valueError("cannot convert float NaN to integer") : JSValue(JSBigInt::createFrom(global(), value));
}

// Conversions to C integers

static JSValue intOrIndex(JSValue value) { return isInt(value) ? value : toIndex(value); }

std::optional<int64_t> toInt64(JSValue value, int& overflow)
{
    value = TRY(intOrIndex(value));
    auto result = int64IfFits(value);
    overflow = result ? 0 : intSign(value);
    return result.value_or(-1);
}

std::optional<int64_t> toInt64(JSValue value, const char* cType)
{
    if (value.isInt32())
        return value.asInt32();
    if (auto result = int64IfFits(TRY(intOrIndex(value))))
        return result;
    return strcmp(cType, "long long") ? overflowError("Python int too large to convert to C %s", cType) : overflowError("int too big to convert");
}

std::optional<int> toCInt(JSValue value)
{
    PoolScope poolScope;
    if (!value.isInt32())
        value = TRY(toIndex(value));
    return value.isInt32() ? std::optional(value.asInt32()) : overflowError("Python int too large to convert to C int");
}

Size intToSize(JSValue value) { return isInt(value) ? toInt64(value, "ssize_t") : typeError("an integer is required"); }

std::optional<uint64_t> toUInt64(JSValue value, const char* cType)
{
    if (!isInt(value))
        return typeError("an integer is required");
    bool isLongLong = !strcmp(cType, "unsigned long long");
    if (intSign(value) < 0)
        return isLongLong ? overflowError("can't convert negative int to unsigned") : overflowError("can't convert negative value to %s", strcmp(cType, "size_t") ? "unsigned int" : cType);
    if (Int128 wide; toWide(value, wide))
        return wide;
    return isLongLong ? overflowError("int too big to convert") : overflowError("Python int too large to convert to C %s", cType);
}

std::optional<uint64_t> toUnsignedArgument(JSValue value, const char* cType)
{
    value = TRY(intOrIndex(value));
    if (intSign(value) < 0)
        return valueError("Cannot convert negative int");
    if (Int128 wide; toWide(value, wide))
        return wide;
    return overflowError("Python int too large for C %s", cType);
}

std::optional<uint64_t> toUInt64Masked(JSValue value)
{
    PoolScope poolScope;
    Magnitude magnitude(TRY(intOrIndex(value)));
    return magnitude.digits.empty() ? 0 : magnitude.isNegative ? -magnitude.digits[0] : magnitude.digits[0];
}

static void negateTwosComplement(auto&& units)
{
    bool carry = true;
    for (auto& unit : units)
        carry = !(unit = ~unit + carry) && carry;
}

JSValue intFromByteArray(Bytes bytes, bool littleEndian, bool isSigned)
{
    bool isNegative = isSigned && !bytes.empty() && (littleEndian ? bytes.back() : bytes.front()) >= 0x80;
    Vector<uint64_t, 8> digits(FillWith { }, bytes.size() / 8 + 1, isNegative ? ~0ULL : 0);
    auto* destination = reinterpret_cast<uint8_t*>(digits.begin());
    littleEndian ? std::copy(bytes.begin(), bytes.end(), destination) : std::reverse_copy(bytes.begin(), bytes.end(), destination);
    if (bytes.size() < 8)
        return pyInt(static_cast<int64_t>(digits[0]));
    if (isNegative)
        negateTwosComplement(digits);
    return intFromDigits(digits.span(), isNegative);
}

bool intToByteArray(JSValue value, std::span<uint8_t> bytes, bool littleEndian, bool isSigned)
{
    Magnitude magnitude(value);
    if (magnitude.isNegative && !isSigned)
        return overflowError("can't convert negative int to unsigned");
    size_t used = (magnitude.bitLength() + 7) / 8;
    if (used > bytes.size())
        return overflowError("int too big to convert");
    std::fill(std::copy_n(reinterpret_cast<const uint8_t*>(magnitude.digits.data()), used, bytes.begin()), bytes.end(), 0);
    if (magnitude.isNegative)
        negateTwosComplement(bytes);
    if (isSigned && used && (bytes.back() >= 0x80) != magnitude.isNegative)
        return overflowError("int too big to convert");
    if (!littleEndian)
        std::ranges::reverse(bytes);
    return true;
}

// Text

constexpr int maxStrDigitsThreshold = 640;

static int digitValue(char c) { return isASCIIDigit(c) ? c - '0' : isASCIIAlpha(c) ? toASCIILower(c) - 'a' + 10 : 37; }

// Empty if malformed. Then `base` is the one to report.
static Maybe parseInt(std::string_view text, int& base)
{
    text = trimSpaces(text);
    bool isNegative = text.starts_with('-');
    text.remove_prefix(isNegative || text.starts_with('+'));
    char prefix = text.size() > 1 && text[0] == '0' ? toASCIILower(text[1]) : 0;
    int prefixBase = prefix == 'x' ? 16 : prefix == 'o' ? 8 : prefix == 'b' ? 2 : 0;
    bool mustBeZero = !base && !prefixBase && text.starts_with('0');
    if (!base)
        base = prefixBase ?: 10;
    if (base == prefixBase)
        text.remove_prefix(text.substr(2).starts_with('_') ? 3 : 2);
    size_t count = 0;
    char previous = '_';
    uint64_t small = 0;
    for (char c : text) {
        if (c == '_' ? previous == '_' : digitValue(c) >= base)
            return JSValue();
        if ((previous = c) != '_' && ++count < 20)
            small = small * base + digitValue(c);
    }
    if (previous == '_')
        return JSValue();
    if (int limit = rt().config.intMaxStrDigits; (base & (base - 1)) && count > maxStrDigitsThreshold && limit > 0 && count > static_cast<size_t>(limit))
        return valueError("Exceeds the limit (%d digits) for integer string conversion: value has %zd digits; use sys.set_int_max_str_digits() to increase the limit", limit, count);
    auto parseBig = [&](std::string digits) { return std::erase(digits, '_'), intFromBigInt(JSBigInt::parseInt(global(), vm(), byteCast<Latin1Character>(bytesOf(digits)), base)); };
    JSValue result = count <= (base <= 10 ? 19 : base <= 16 ? 16 : 12) ? pyInt(small) : TRY(parseBig(std::string(text)));
    if (mustBeZero && result != jsNumber(0)) {
        base = 0;
        return JSValue();
    }
    return isNegative ? TRY(negative(result)) : result;
}

static JSValue invalidLiteral(int base, JSValue text) { return text ? valueError("invalid literal for int() with base %d: %.200R", base, text) : JSValue(); }

JSValue intFromString(std::string_view text, int base)
{
    JSValue result = TRY(parseInt(text, base));
    return result ? result : invalidLiteral(base, decodeUTF8(bytesOf(text.substr(0, 200))));
}

JSValue intFromStr(JSValue text, int base)
{
    int parsedBase = base;
    JSValue result = TRY(parseInt(asciiView(digitsAndSpacesToASCII(asStr(text))), parsedBase));
    return result ? result : invalidLiteral(base, text);
}

JSValue intFromBytesLiteral(Bytes text, int base)
{
    int parsedBase = base;
    JSValue result = TRY(parseInt(textOf(text), parsedBase));
    return result ? result : invalidLiteral(base, newBytes(textOf(text).substr(0, 200)));
}

JSString* intToStr(JSValue value, int base, bool withPrefix)
{
    if (value.isInt32() && base == 10)
        return int32ToString(vm(), value.asInt32(), 10);
    Magnitude magnitude(value);
    StrBuilder builder;
    if (magnitude.isNegative)
        builder.append('-');
    if (withPrefix && base != 10)
        builder.append(base == 16 ? "0x" : base == 8 ? "0o" : "0b");
    if (magnitude.digits.size() <= 1) {
        char buffer[64];
        builder.append(std::string_view(buffer, std::to_chars(buffer, std::end(buffer), magnitude.single, base).ptr));
        return builder.finish();
    }
    int limit = base == 10 ? rt().config.intMaxStrDigits : 0;
    auto exceedsLimit = [&](int64_t digits) { return limit > 0 && digits > limit && digits > maxStrDigitsThreshold; };
    String text = exceedsLimit(magnitude.bitLength() * 3 / 10) ? String() : JSBigInt::tryGetString(vm(), toBigInt(value), base);
    if (text.isNull() || exceedsLimit(text.length() - magnitude.isNegative))
        return limit ? valueError("Exceeds the limit (%d digits) for integer string conversion; use sys.set_int_max_str_digits() to increase the limit", limit) : memoryError();
    builder.append(text.span8().subspan(magnitude.isNegative));
    return builder.finish();
}

// Arithmetic

using BigOperation = JSValue (*)(JSGlobalObject*, JSBigInt*, JSBigInt*);
static JSValue big(BigOperation operation, JSValue a, JSValue b) { return intFromBigInt(operation(global(), toBigInt(a), toBigInt(b))); }

#define DEFINE(name, op, operation) \
    static JSValue name(JSValue a, JSValue b) \
    { \
        Int128 x, y; \
        return toWide(a, x) && toWide(b, y) ? pyIntSlow(x op y) : big(JSBigInt::operation, a, b); \
    }
DEFINE(intAdd, +, add) DEFINE(intSubtract, -, sub) DEFINE(intAnd, &, bitwiseAnd) DEFINE(intOr, |, bitwiseOr) DEFINE(intXor, ^, bitwiseXor)
#undef DEFINE
static JSValue intNegate(JSValue value) { return intSubtract(jsNumber(0), value); }
static JSValue intAbs(JSValue value) { return intSign(value) < 0 ? intNegate(value) : exactInt(value); }

static JSValue intMultiply(JSValue a, JSValue b)
{
    Int128 x, y;
    if (!toWide(a, x) || !toWide(b, y))
        return big(JSBigInt::multiply, a, b);
    UInt128 product = static_cast<UInt128>(static_cast<uint64_t>(x < 0 ? -x : x)) * static_cast<uint64_t>(y < 0 ? -y : y);
    bool isNegative = (x < 0) != (y < 0);
    return product >> 127 ? intFromDigits({ reinterpret_cast<uint64_t*>(&product), 2 }, isNegative) : pyIntSlow(isNegative ? -product : product);
}

static bool intDivide(JSValue a, JSValue b, JSValue* quotient, JSValue& remainder)
{
    if (!intSign(b))
        return zeroDivisionError("division by zero");
    if (Int128 x, y; toWide(a, x) && toWide(b, y)) {
        uint64_t dividend = x < 0 ? -x : x;
        uint64_t divisor = y < 0 ? -y : y;
        Int128 q = dividend / divisor;
        if ((x < 0) != (y < 0))
            q = -q - !!(dividend % divisor);
        if (quotient)
            *quotient = pyIntSlow(q);
        remainder = pyIntSlow(x - q * y);
        return true;
    }
    if (quotient)
        *quotient = TRY(big(JSBigInt::divide, a, b));
    remainder = TRY(quotient ? intSubtract(a, TRY(intMultiply(*quotient, b))) : big(JSBigInt::remainder, a, b));
    if (intSign(remainder) != -intSign(b))
        return true;
    if (quotient)
        *quotient = TRY(intSubtract(*quotient, jsNumber(1)));
    return !!(remainder = intAdd(remainder, b));
}

static JSValue intModulo(JSValue a, JSValue b) { return intDivide(a, b, nullptr, a) ? a : JSValue(); }
static JSValue intDivmod(JSValue a, JSValue b) { return intDivide(a, b, &a, b) ? tupleOf(a, b) : nullptr; }
static JSValue intFloorDivide(JSValue a, JSValue b)
{
    if (a.isHeapBigInt() && intSign(a) * intSign(b) > 0 && bitLength(a) > 64)
        return big(JSBigInt::divide, a, b);
    return intDivide(a, b, &a, b) ? a : JSValue();
}

JSValue intShiftLeft(JSValue value, int64_t count)
{
    Int128 wide;
    return toWide(value, wide) && (count < 63 || !wide) ? pyIntSlow(wide * (1LL << count % 63)) : big(JSBigInt::leftShift, value, pyInt(count));
}

JSValue intShiftRight(JSValue value, int64_t count)
{
    Int128 wide;
    return toWide(value, wide) ? pyIntSlow(wide >> std::min<int64_t>(count, 127)) : big(JSBigInt::signedRightShift, value, pyInt(count));
}

static JSValue intLeftShift(JSValue a, JSValue b)
{
    if (intSign(b) < 0)
        return valueError("negative shift count");
    auto digitsFor = [](uint64_t bits) { return (bits + 29) / 30; };
    return b.isInt32() || !intSign(a) || digitsFor(bitLength(a)) + digitsFor(clampToInt64(b)) <= (INT64_MAX - 1) / 30 ? intShiftLeft(a, clampToInt64(b)) : overflowError("too many digits in integer");
}
static JSValue intRightShift(JSValue a, JSValue b) { return intSign(b) < 0 ? valueError("negative shift count") : intShiftRight(a, clampToInt64(b)); }

static JSValue intTrueDivide(JSValue a, JSValue b)
{
    int64_t aBits = bitLength(a);
    int64_t bBits = bitLength(b);
    if (!bBits)
        return zeroDivisionError("division by zero");
    if (aBits <= DBL_MANT_DIG && bBits <= DBL_MANT_DIG)
        return pyFloat(*intToDouble(a) / *intToDouble(b));
    double sign = (intSign(a) < 0) != (intSign(b) < 0) ? -1 : 1;
    int64_t difference = aBits - bBits;
    if (!aBits || difference < DBL_MIN_EXP - DBL_MANT_DIG - 1)
        return pyFloat(sign * 0.0);
    if (difference <= DBL_MAX_EXP) {
        int shift = std::max<int>(difference, DBL_MIN_EXP) - DBL_MANT_DIG - 2;
        TRY(intDivide(TRY(intShiftLeft(TRY(intAbs(a)), std::max(-shift, 0))), TRY(intShiftLeft(TRY(intAbs(b)), std::max(shift, 0))), &a, b));
        uint64_t x = clampToInt64(a) | !!intSign(b);
        uint64_t mask = 1ULL << (std::max<int>(std::bit_width(x), DBL_MIN_EXP - shift) - DBL_MANT_DIG - 1);
        if ((x & mask) && (x & (3 * mask - 1)))
            x += mask;
        if (double result = ldexp(x & ~(2 * mask - 1), shift); !std::isinf(result))
            return pyFloat(sign * result);
    }
    return overflowError("integer division result too large for a float");
}

static JSValue modularInverse(JSValue a, JSValue n)
{
    JSValue b = jsNumber(1);
    JSValue c = jsNumber(0);
    while (intSign(n)) {
        JSValue quotient, remainder;
        TRY(intDivide(a, n, &quotient, remainder));
        a = std::exchange(n, remainder);
        b = std::exchange(c, TRY(intSubtract(b, TRY(intMultiply(quotient, c)))));
    }
    return compareInts(a, jsNumber(1)) ? valueError("base is not invertible for the given modulus") : b;
}

static JSValue intPower(JSValue base, JSValue exponent, JSValue modulus)
{
    JSValue positiveModulus;
    if (modulus) {
        if (!intSign(modulus))
            return valueError("pow() 3rd argument cannot be 0");
        if ((positiveModulus = TRY(intAbs(modulus))) == jsNumber(1))
            return jsNumber(0);
        if (intSign(exponent) < 0)
            base = TRY(modularInverse(base, positiveModulus));
        base = TRY(intModulo(base, positiveModulus));
    } else if (base == jsNumber(2))
        return intShiftLeft(jsNumber(1), clampToInt64(exponent));
    auto multiply = [&](JSValue a, JSValue b) -> JSValue {
        a = TRY(intMultiply(a, b));
        return modulus ? intModulo(a, positiveModulus) : a;
    };
    Magnitude bits(exponent);
    JSValue result = jsNumber(1);
    for (int64_t i = bits.bitLength(); i--;) {
        result = TRY(multiply(result, result));
        if (bits.bit(i))
            result = TRY(multiply(result, base));
        TRY(checkSignals());
    }
    return modulus ? intModulo(result, modulus) : result;
}

JSValue intGCD(JSValue a, JSValue b)
{
    a = TRY(intAbs(a));
    b = TRY(intAbs(b));
    Int128 x, y;
    while (!toWide(a, x) || !toWide(b, y)) {
        if (!intSign(b))
            return a;
        a = std::exchange(b, TRY(big(JSBigInt::remainder, a, b)));
    }
    return pyInt(std::gcd<uint64_t, uint64_t>(x, y));
}

PyTuple* intDivmodNear(JSValue a, JSValue b)
{
    if (!isInt(a) || !isInt(b))
        return typeError("non-integer arguments in division");
    JSValue quotient, remainder;
    TRY(intDivide(a, b, &quotient, remainder));
    int excess = compareInts(TRY(intShiftLeft(remainder, 1)), b) * intSign(b);
    if (excess < 0 || (!excess && !(*toUInt64Masked(quotient) & 1)))
        return tupleOf(quotient, remainder);
    return tupleOf(TRY(intAdd(quotient, jsNumber(1))), TRY(intSubtract(remainder, b)));
}

template<JSValue operation(JSValue, JSValue)> static JSValue binary(JSValue a, JSValue b) { return isInt(a) && isInt(b) ? operation(a, b) : NotImplemented; }

static Truth isLittleEndian(JSString* byteOrder) { return equalStrings(byteOrder, "little") ? true : equalStrings(byteOrder, "big") ? Truth(false) : valueError("byteorder must be either 'little' or 'big'"); }

static JSValue newInt(JSValue x, JSValue baseObject)
{
    if (!x)
        return baseObject ? typeError("int() missing string argument") : jsNumber(0);
    if (!baseObject)
        return toInt(x);
    ssize base = TRY(toSize(baseObject, nullptr));
    if ((base && base < 2) || base > 36)
        return valueError("int() base must be >= 2 and <= 36, or 0");
    if (isStr(x))
        return intFromStr(x, base);
    if (!isBytes(x) && !isByteArray(x))
        return typeError("int() can't convert non-string with explicit base");
    return intFromBytesLiteral(isBytes(x) ? as<PyBytes>(x)->span() : as<PyByteArray>(x)->span(), base);
}

PY_TYPE(int_, "int", PyBox, object)
ONLY_WRITES(int_, Nothing, ALL)
NEW(int_, "(x=<unrepresentable>, /, base=<unrepresentable>)")(PyType* type, JSValue x, JSValue base) { return boxUnless(type == ty().int_, type, TRY(newInt(x, base))); }
SLOT(int_, tp_vectorcall)(PyType* type, const Args& args)
{
    if (args.keywords)
        return type->tp_new(type, args);
    return args.size() <= 2 ? newInt(args.get(0), args.get(1)) : typeError("int expected at most 2 arguments, got %zd", args.size());
}
SLOT(int_, tp_repr)(JSValue self) { return intToStr(self); }
SLOT(int_, tp_hash)(JSValue self) { return hashInt(self); }
SLOT(int_, tp_richcompare)(JSValue self, JSValue other, CompareOp op) { return isInt(other) ? pyBool(compareWith(op, compareInts(self, other), 0)) : NotImplemented; }
USE_SLOT(int_, nb_add, binary<intAdd>)
USE_SLOT(int_, nb_subtract, binary<intSubtract>)
USE_SLOT(int_, nb_multiply, binary<intMultiply>)
USE_SLOT(int_, nb_remainder, binary<intModulo>)
USE_SLOT(int_, nb_divmod, binary<intDivmod>)
USE_SLOT(int_, nb_floor_divide, binary<intFloorDivide>)
USE_SLOT(int_, nb_true_divide, binary<intTrueDivide>)
USE_SLOT(int_, nb_lshift, binary<intLeftShift>)
USE_SLOT(int_, nb_rshift, binary<intRightShift>)
USE_SLOT(int_, nb_and, binary<intAnd>)
USE_SLOT(int_, nb_or, binary<intOr>)
USE_SLOT(int_, nb_xor, binary<intXor>)
USE_SLOT(int_, nb_negative, intNegate)
USE_SLOT(int_, nb_absolute, intAbs)
USE_SLOT(int_, nb_positive, exactInt)
USE_SLOT(int_, nb_int, exactInt)
USE_SLOT(int_, nb_index, exactInt)
SLOT(int_, nb_power)(JSValue base, JSValue exponent, JSValue modulus)
{
    if (!isInt(base) || !isInt(exponent) || (!isNone(modulus) && !isInt(modulus)))
        return NotImplemented;
    return isNone(modulus) && intSign(exponent) < 0 ? ty().float_->nb_power(base, exponent, modulus) : intPower(base, exponent, unlessNone(modulus));
}
SLOT(int_, nb_bool)(JSValue self) { return !!intSign(self); }
SLOT(int_, nb_invert)(JSValue self) { return intSubtract(jsNumber(-1), self); }
SLOT(int_, nb_float)(JSValue self) { return pyFloat(TRY(intToDouble(self))); }
GETTER(int_, real)(JSValue self) { return exactInt(self); }
GETTER(int_, imag)(JSValue) { return jsNumber(0); }
GETTER(int_, numerator)(JSValue self) { return exactInt(self); }
GETTER(int_, denominator)(JSValue) { return jsNumber(1); }
DEF(int_, conjugate)(JSValue self) { return exactInt(self); }
ALIAS(int_, __trunc__, int_, conjugate)
ALIAS(int_, __floor__, int_, conjugate)
ALIAS(int_, __ceil__, int_, conjugate)
DEF(int_, __getnewargs__)(JSValue self) { return tupleOf(exactInt(self)); }
DEF(int_, __format__)(JSValue self, Str spec) { return formatWith(formatInt, self, spec); }
DEF(int_, __sizeof__)(JSValue self) { return pyInt(typeOf(self)->basicSize + typeOf(self)->itemSize * std::max<ssize>((bitLength(self) + 29) / 30, 1)); }
DEF(int_, __round__)(JSValue self, JSValue digits)
{
    if (isNone(digits) || intSign(digits = TRY(toIndex(digits))) >= 0)
        return exactInt(self);
    return intSubtract(self, TRY(intDivmodNear(self, TRY(intPower(jsNumber(10), digits, { }))))->at(1));
}
DEF(int_, bit_length)(JSValue self) { return pyInt(bitLength(self)); }
DEF(int_, bit_count)(JSValue self)
{
    int64_t result = 0;
    for (Magnitude magnitude(self); uint64_t digit : magnitude.digits)
        result += std::popcount(digit);
    return pyInt(result);
}
DEF(int_, as_integer_ratio)(JSValue self) { return tupleOf(exactInt(self), jsNumber(1)); }
DEF(int_, is_integer)(JSValue) { return True; }
DEF(int_, to_bytes)(JSValue self, NonNegative length, JSString* byteOrder, bool isSigned)
{
    bool littleEndian = TRY(isLittleEndian(byteOrder));
    PyBytes* result = TRY(newBytes(length));
    TRY(intToByteArray(self, { result->data(), static_cast<size_t>(length) }, littleEndian, isSigned));
    return result;
}
CLASSMETHOD(int_, from_bytes)(PyType* type, JSValue object, JSString* byteOrder, bool isSigned)
{
    bool littleEndian = TRY(isLittleEndian(byteOrder));
    Buffer buffer;
    TRY(buffer.acquire(hasBuffer(object) ? object : TRY(toBytes(object))));
    JSValue result = TRY(intFromByteArray(buffer.span(), littleEndian, isSigned));
    buffer.release();
    return type == ty().int_ ? result : call(type, result);
}

PY_TYPE(bool_, "bool", PyBox, int_)
NEW(bool_)(PyType*, JSValue value) { return pyBool(isTrue(value)); }
SLOT(bool_, tp_repr)(JSValue self) { return self.isTrue() ? ID(True) : ID(False); }
SLOT(bool_, nb_and)(JSValue a, JSValue b) { return a.isBoolean() && b.isBoolean() ? pyBool(a.isTrue() && b.isTrue()) : binary<intAnd>(a, b); }
SLOT(bool_, nb_or)(JSValue a, JSValue b) { return a.isBoolean() && b.isBoolean() ? pyBool(a.isTrue() || b.isTrue()) : binary<intOr>(a, b); }
SLOT(bool_, nb_xor)(JSValue a, JSValue b) { return a.isBoolean() && b.isBoolean() ? pyBool(a != b) : binary<intXor>(a, b); }
SLOT(bool_, nb_invert)(JSValue self)
{
    TRY(deprecationWarning("Bitwise inversion '~' on bool is deprecated and will be removed in Python 3.16. This returns the bitwise inversion of the underlying int object and is usually not what you "
        "expect from negating a bool. Use the 'not' operator for boolean negation or ~int(x) if you really want the bitwise inversion of the underlying int."));
    return int__nb_invert(self);
}

#include "PyInt.inc"

} // namespace JSC::Py
