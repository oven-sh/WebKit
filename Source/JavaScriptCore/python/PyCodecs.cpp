#include "config.h"
#include "Py.h"

#include <wtf/SIMDUTF.h>

namespace JSC::Py {

static bool isSurrogate(char32_t c) { return U_IS_SURROGATE(c); }
static bool isNamed(const char* errors, const char* name) { return errors && !strcmp(errors, name); }

static void appendUnit(BytesBuilder& output, char32_t unit, int size, bool isBigEndian)
{
    for (int i = 0; i < size; ++i)
        output.append(unit >> 8 * (isBigEndian ? size - 1 - i : i));
}

static char32_t readUnit(const uint8_t* input, int size, bool isBigEndian)
{
    char32_t unit = 0;
    for (int i = 0; i < size; ++i)
        unit |= static_cast<char32_t>(input[i]) << 8 * (isBigEndian ? size - 1 - i : i);
    return unit;
}

static void appendUTF8(BytesBuilder& output, char32_t c)
{
    uint8_t buffer[4];
    size_t length = 0;
    U8_APPEND_UNSAFE(buffer, length, c);
    output.append(Bytes { buffer, length });
}

// Error handlers

enum ErrorKind { Encoding = 1, Decoding = 2, Translating = 4 };
struct ErrorRange {
    bool initialize(JSValue exception, int accepted)
    {
        kind = isInstanceOf(exception, ty().UnicodeEncodeError) ? Encoding : isInstanceOf(exception, ty().UnicodeDecodeError) ? Decoding : isInstanceOf(exception, ty().UnicodeTranslateError) ? Translating : 0;
        if (!(kind & accepted))
            return typeError("don't know how to handle %T in error callback", exception);
        error = as<PyUnicodeError>(exception);
        return error->range(kind == Decoding, start, end);
    }
    char32_t at(ssize i) const { return kind == Decoding ? as<PyBytes>(error->object)->data()[i] : Str(error->object.get())[i]; }
    Failure reraise() const { return raiseObject(typeOf(error), error); }
    PyUnicodeError* error;
    int kind;
    ssize start;
    ssize end;
};

static JSValue replaceEach(JSValue exception, int accepted, const auto& append)
{
    ErrorRange range;
    TRY(range.initialize(exception, accepted));
    StrBuilder builder;
    for (ssize i = range.start; i < range.end; ++i)
        append(builder, range.at(i));
    return tupleOf(TRY(builder.finish()), pyInt(range.end));
}

static JSValue strictErrors(JSValue, const Args& args) { return isException(args[0]) ? raiseObject(typeOf(args[0]), args[0]) : typeError("codec must pass exception instance"); }
static JSValue ignoreErrors(JSValue, const Args& args) { return replaceEach(args[0], Encoding | Decoding | Translating, [](StrBuilder&, char32_t) { }); }
static JSValue xmlErrors(JSValue, const Args& args) { return replaceEach(args[0], Encoding, [](StrBuilder& builder, char32_t c) { builder.appendFormat("&#%d;", c); }); }
static JSValue backslashErrors(JSValue, const Args& args) { return replaceEach(args[0], Encoding | Decoding | Translating, [](StrBuilder& builder, char32_t c) { builder.appendEscape(c); }); }
static bool loadCharacterNames() { return !!LAZY(getAttr(importModule(ID(unicodedata)) ?: raise(ty().ImportError, "PyCapsule_Import could not import module \"unicodedata\""), ID(_ucnhash_CAPI))); }
static JSValue nameErrors(JSValue, const Args& args)
{
    TRY(!isInstanceOf(args[0], ty().UnicodeEncodeError) || loadCharacterNames());
    return replaceEach(args[0], Encoding, [](StrBuilder& builder, char32_t c) {
        if (std::string name = Unicode::nameOf(c); !name.empty())
            builder.appendFormat("\\N{%s}", name);
        else
            builder.appendEscape(c);
    });
}

static JSValue replaceErrors(JSValue, const Args& args)
{
    ErrorRange range;
    TRY(range.initialize(args[0], Encoding | Decoding | Translating));
    return tupleOf(TRY(sequenceRepeat(characterStr(range.kind == Encoding ? '?' : 0xfffd), range.kind == Decoding ? 1 : range.end - range.start)), pyInt(range.end));
}

static JSValue surrogatePassErrors(JSValue, const Args& args)
{
    ErrorRange range;
    TRY(range.initialize(args[0], Encoding | Decoding));
    if (!range.error->encoding || !isStr(range.error->encoding))
        return typeError("UnicodeError 'encoding' attribute must be a string");
    TRY(utf8(range.error->encoding));
    String name = view(asStr(range.error->encoding)).convertToASCIILowercase().removeCharacters([&](char16_t c) { return (c == '-' || c == '_') && !view(asStr(range.error->encoding)).endsWith(c); });
    bool isBigEndian = name.endsWith("be"_s);
    bool isUTF8 = name == "utf8"_s || name == "cp65001"_s;
    if (isBigEndian || name.endsWith("le"_s))
        name = name.left(name.length() - 2);
    int size = isUTF8 ? 3 : name == "utf16"_s ? 2 : name == "utf32"_s ? 4 : 0;
    if (!size)
        return range.reraise();
    if (range.kind == Decoding) {
        Bytes input = as<PyBytes>(range.error->object)->span().subspan(range.start);
        char32_t c = std::ssize(input) >= size ? readUnit(input.data(), size, isBigEndian || isUTF8) : 0;
        if (isUTF8)
            c = (c & 0xf0c0c0) == 0xe08080 ? (c >> 4 & 0xf000) | (c >> 2 & 0xfc0) | (c & 0x3f) : 0;
        return isSurrogate(c) ? tupleOf(characterStr(c), pyInt(range.start + size)) : range.reraise();
    }
    BytesBuilder output;
    for (ssize i = range.start; i < range.end; ++i) {
        if (!isSurrogate(range.at(i)))
            return range.reraise();
        isUTF8 ? appendUTF8(output, range.at(i)) : appendUnit(output, range.at(i), size, isBigEndian);
    }
    return tupleOf(TRY(output.finish()), pyInt(range.end));
}

static bool isEscapedByte(char32_t c) { return c >= 0xdc80 && c <= 0xdcff; }

static JSValue surrogateEscapeErrors(JSValue, const Args& args)
{
    ErrorRange range;
    TRY(range.initialize(args[0], Encoding | Decoding));
    ssize i = range.start;
    if (range.kind == Decoding) {
        StrBuilder builder;
        while (i < std::min(range.end, range.start + 4) && range.at(i) >= 128)
            builder.append(static_cast<char32_t>(0xdc00 + range.at(i++)));
        return builder.isEmpty() ? range.reraise() : tupleOf(builder.finish(), pyInt(i));
    }
    BytesBuilder output;
    while (i < range.end && isEscapedByte(range.at(i)))
        output.append(range.at(i++));
    return i < range.end ? range.reraise() : tupleOf(TRY(output.finish()), pyInt(range.end));
}

#define HANDLER(name, suffix, function, doc) { name, { name suffix, function, MethodDef::Def, MethodDef::OneArgument, "($self, object, /)", *doc ? "Implements the '" name "' error handling, which " doc : nullptr } }
static const std::pair<const char*, MethodDef> builtinHandlers[] = {
    HANDLER("strict", "_errors", strictErrors, "raises a UnicodeError on coding errors."),
    HANDLER("ignore", "_errors", ignoreErrors, "ignores malformed data and continues."),
    HANDLER("replace", "_errors", replaceErrors, "replaces malformed data with a replacement marker."),
    HANDLER("xmlcharrefreplace", "_errors", xmlErrors, "replaces an unencodable character with the appropriate XML character reference."),
    HANDLER("backslashreplace", "_errors", backslashErrors, "replaces malformed data with a backslashed escape sequence."),
    HANDLER("namereplace", "_errors", nameErrors, "replaces an unencodable character with a \\N{...} escape sequence."),
    HANDLER("surrogatepass", "", surrogatePassErrors, ""),
    HANDLER("surrogateescape", "", surrogateEscapeErrors, ""),
};

static PyDict* errorRegistry()
{
    return asDict(UNTIL(EndOfErrorHandlers, [] {
        PyDict* registry = newDict();
        for (auto& [name, def] : builtinHandlers)
            registry->set(intern(name), newBuiltin(def, { }));
        return registry;
    }()));
}

JSValue lookupErrorHandler(const char* name)
{
    JSValue handler = errorRegistry()->get(newStr(name ? name : "strict"));
    return handler ? handler : raise(ty().LookupError, "unknown error handler name '%.400s'", name);
}

struct Coder {
    JSValue exceptionFor(PyType* type, const auto& object, ssize start, ssize end, const char* reason)
    {
        if (!exception)
            return exception = call(type, newStr(encoding), TRY(object()), pyInt(start), pyInt(end), newStr(reason));
        as<PyUnicodeError>(exception)->start = start;
        as<PyUnicodeError>(exception)->end = end;
        as<PyUnicodeError>(exception)->reason = newStr(reason);
        return exception;
    }

    // Returns the replacement.
    JSValue callHandler(PyType* type, const auto& object, ssize start, ssize end, const char* reason)
    {
        TRY(handler || (handler = lookupErrorHandler(errors)));
        JSValue result = TRY(call(handler, TRY(exceptionFor(type, object, start, end, reason))));
        bool isDecoding = type == ty().UnicodeDecodeError;
        bool isPair = isTuple(result) && asTuple(result)->size() == 2;
        if (isPair && (!isDecoding || isStr(asTuple(result)->at(0))))
            position = TRY(toInt64(asTuple(result)->at(1), "ssize_t"));
        if (!isPair || !(isStr(asTuple(result)->at(0)) || (!isDecoding && isBytes(asTuple(result)->at(0)))))
            return typeError(isDecoding ? "decoding error handler must return (str, int) tuple" : "encoding error handler must return (str/bytes, int) tuple");
        return asTuple(result)->at(0);
    }

    bool checkPosition(ssize size)
    {
        if (position < 0)
            position += size;
        return isValidIndex(position, size + 1) || indexError("position %zd from error handler out of bounds", position);
    }

    // Without asking what has been registered.
    bool implements(const char* name) const { return !strcmp(errors ?: "strict", name) && strchr(implemented, name[!strncmp(name, "su", 2) * 9]); }

    const char* encoding;
    const char* errors;
    const char* implemented; // Initials, those of "escape" and "pass" after "surrogate".
    Held<> exception { };
    Held<> handler { };
    ssize position { 0 };
};

struct Decoder : Coder {
    Decoder(const char* encoding, const char* errors, Bytes input, const char* implemented = "") : Coder { encoding, errors, implemented }, input(input) { output.reserve(input.size()); }
    ssize remaining() const { return input.size() - position; }
    uint8_t peek(ssize ahead = 0) const { return input[position + ahead]; }
    void emit(char32_t c, ssize length)
    {
        output.append(c);
        position += length;
    }

    bool fail(const char* reason, ssize start, ssize end)
    {
        position = end;
        if (implements("replace") || implements("ignore"))
            output.appendRepeated(0xfffd, *errors == 'r');
        else if (implements("surrogateescape"))
            std::for_each(&input[start], input.data() + end, [&](char32_t byte) { output.append(static_cast<char32_t>(0xdc00 + byte)); });
        else {
            output.append(asStr(TRY(callHandler(ty().UnicodeDecodeError, [&] { return newBytes(input); }, start, end, reason))));
            TRY(as<PyUnicodeError>(exception)->range(true, start, end));
            input = as<PyBytes>(as<PyUnicodeError>(exception)->object)->span();
        }
        return checkPosition(input.size());
    }
    bool fail(const char* reason, ssize length) { return fail(reason, position, position + length); }

    JSString* finish(ssize* consumed)
    {
        if (consumed)
            *consumed = position;
        return output.finish();
    }

    Bytes input;
    StrBuilder output;
};

struct Encoder : Coder {
    Encoder(const char* encoding, const char* errors, const char* implemented, JSValue input, const char* reason, int unitSize = 1) : Coder { encoding, errors, implemented }, input(input), text(input), reason(reason), unitSize(unitSize) { output.reserve(text.size() * unitSize); }

    JSValue replacementFor(ssize start, ssize end)
    {
        if (implements("strict"))
            return fail(start, end);
        if (!implements("ignore") && !implements("replace") && !implements("backslashreplace") && !implements("xmlcharrefreplace"))
            return callHandler(ty().UnicodeEncodeError, [&] { return input; }, start, end, reason);
        StrBuilder builder;
        for (; position < end; ++position)
            *errors == 'r' ? builder.append('?') : *errors == 'b' ? builder.appendEscape(text[position]) : *errors == 'x' ? void(builder.appendFormat("&#%d;", text[position])) : void();
        return builder.finish();
    }
    Failure fail(ssize start, ssize end) { return raiseObject(ty().UnicodeEncodeError, exceptionFor(ty().UnicodeEncodeError, [&] { return input; }, start, end, reason)); }

    // put(character, shouldWrite) says whether the character can be encoded.
    PyBytes* run(const auto& put, char32_t replacementLimit = 128)
    {
        for (PoolMark mark; position < text.size(); mark.reset()) {
            if (TRY(Truth(put(text[position], true)))) {
                ++position;
                continue;
            }
            if (isEscapedByte(text[position]) && implements("surrogateescape")) {
                output.append(text[position++]);
                continue;
            }
            ssize start = position;
            ssize end = start + 1;
            while (unitSize == 1 && end < text.size() && !TRY(Truth(put(text[end], false))))
                ++end;
            JSValue replacement = TRY(replacementFor(start, end));
            TRY(checkPosition(text.size()));
            bool isValid = true;
            if (isBytes(replacement)) {
                isValid = !(as<PyBytes>(replacement)->size() % unitSize);
                output.append(as<PyBytes>(replacement)->span());
            } else {
                for (char32_t c : Str(replacement))
                    isValid = isValid && c < replacementLimit && TRY(Truth(put(c, true)));
            }
            TRY(isValid || fail(start, end));
        }
        return output.finish();
    }

    JSValue input;
    Str text;
    const char* reason;
    int unitSize;
    BytesBuilder output;
};

// UTF-8

static JSString* decodeValidUTF8(Bytes input)
{
    const char* data = textOf(input).data();
    size_t length = simdutf::utf16_length_from_utf8(data, input.size());
    if (length == 1)
        return characterStr(input.size() == 2 ? (input[0] & 0x1f) << 6 | (input[1] & 0x3f) : (input[0] & 0xf) << 12 | (input[1] & 0x3f) << 6 | (input[2] & 0x3f));
    if (std::ranges::max(input) < 0xc4) {
        std::span<Latin1Character> characters;
        JSString* result = TRY(newUninitializedStr(length, characters));
        std::ignore = simdutf::convert_valid_utf8_to_latin1(data, input.size(), byteCast<char>(characters).data());
        return result;
    }
    std::span<char16_t> characters;
    JSString* result = TRY(newUninitializedStr(length, characters));
    std::ignore = simdutf::convert_valid_utf8_to_utf16(data, input.size(), characters.data());
    return result;
}

JSString* decodeUTF8(Bytes input, const char* errors, ssize* consumed)
{
    if (consumed)
        *consumed = input.size();
    if (charactersAreAllASCII(byteCast<Latin1Character>(input)))
        return decodeLatin1(input);
    auto validation = simdutf::validate_utf8_with_errors(textOf(input).data(), input.size());
    if (!validation.error)
        return decodeValidUTF8(input);
    Decoder decoder("utf-8", errors, input, "ire");
    decoder.output.append(TRY(decodeUTF8(input.first(decoder.position = validation.count))));
    while (decoder.remaining()) {
        char32_t c = decoder.peek();
        int length = c < 0x80 ? 1 : c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c < 0xf5 ? 4 : 0;
        uint8_t min = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
        uint8_t max = c == 0xed && !(consumed && decoder.remaining() == 2) ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
        int valid = 1;
        for (c &= 0xff >> length; valid < length && valid < decoder.remaining() && decoder.peek(valid) >= std::exchange(min, 0x80) && decoder.peek(valid) <= std::exchange(max, 0xbf); ++valid)
            c = c << 6 | (decoder.peek(valid) & 0x3f);
        if (valid == length)
            decoder.emit(c, length);
        else if (bool isIncomplete = length && valid == decoder.remaining(); isIncomplete && consumed)
            break;
        else
            TRY(decoder.fail(isIncomplete ? "unexpected end of data" : length ? "invalid continuation byte" : "invalid start byte", valid));
    }
    return decoder.finish(consumed);
}

PyBytes* encodeUTF8(JSValue object, const char* errors)
{
    JSString* string = asStr(object);
    KeptString kept { string };
    StringView text = view(string);
    if (text.is8Bit()) {
        auto characters = byteCast<char>(text.span8());
        size_t size = simdutf::utf8_length_from_latin1(characters.data(), characters.size());
        if (size == characters.size())
            return newBytes(asciiView(string));
        PyBytes* result = TRY(newBytes(size));
        std::ignore = simdutf::convert_latin1_to_utf8(characters.data(), characters.size(), byteCast<char>(result->data()));
        return result;
    }
    if (auto units = text.span16(); simdutf::validate_utf16(units.data(), units.size())) {
        PyBytes* result = TRY(newBytes(simdutf::utf8_length_from_utf16(units.data(), units.size())));
        std::ignore = simdutf::convert_valid_utf16_to_utf8(units.data(), units.size(), byteCast<char>(result->data()));
        return result;
    }
    Encoder encoder("utf-8", errors, "irbxep", object, "surrogates not allowed");
    return encoder.run([&, passes = encoder.implements("surrogatepass")](char32_t c, bool shouldWrite) {
        if (isSurrogate(c) && !passes)
            return false;
        if (shouldWrite)
            appendUTF8(encoder.output, c);
        return true;
    });
}

std::optional<CString> utf8(JSValue string) { return CString(asStr(string)->is8Bit() && isASCII(asStr(string)) ? asciiView(asStr(string)) : textOf(TRY(encodeUTF8(string))->span())); }
std::optional<CString> utf8WithoutNulls(JSValue string) 
{
    auto result = utf8(string);
    return result && result->view().contains('\0') ? valueError("embedded null character") : WTF::move(result);
}
static bool areNamesUTF8() { return rt().config.utf8Mode || rt().config.filesystemEncoding == "utf-8"; }
JSString* fsDecode(std::string_view text) { return areNamesUTF8() ? decodeUTF8(bytesOf(text), rt().config.filesystemErrors) : rt().hasFilesystemCodec ? decode(bytesOf(text), rt().config.filesystemEncoding, rt().config.filesystemErrors) : decodeLocale(text); }
PyBytes* fsEncode(JSValue string) { return areNamesUTF8() ? encodeUTF8(string, rt().config.filesystemErrors) : rt().hasFilesystemCodec ? encode(string, rt().config.filesystemEncoding, rt().config.filesystemErrors) : encodeLocale(string); }

JSValue fsPath(JSValue path)
{
    if (isStr(path) || isBytes(identityOf(path)))
        return identityOf(path);
    JSValue method = lookupSpecial(path, ID(__fspath__)).value_or(JSValue());
    if (!method || isNone(method))
        return typeError("expected str, bytes or os.PathLike object, not %.200s", typeOf(path)->shortName());
    JSValue result = TRY(callOnce(method));
    return isStr(result) || isBytes(result) ? result : typeError("expected %.200s.__fspath__() to return str or bytes, not %.200s", typeOf(path)->shortName(), typeOf(result)->shortName());
}

PyBytes* fsConvert(JSValue path)
{
    path = TRY(fsPath(path));
    PyBytes* result = TRY(isBytes(path) ? as<PyBytes>(path) : fsEncode(path));
    return textOf(result->span()).contains('\0') ? valueError("embedded null byte") : result;
}

JSValue fsDecodePath(JSValue path)
{
    path = TRY(fsPath(path));
    if (isBytes(path))
        path = TRY(fsDecode(textOf(as<PyBytes>(path)->span())));
    return view(asStr(path)).contains('\0') ? valueError("embedded null character") : path;
}

// ASCII and Latin-1

JSString* decodeASCII(Bytes input, const char* errors)
{
    if (charactersAreAllASCII(byteCast<Latin1Character>(input)))
        return decodeLatin1(input);
    Decoder decoder("ascii", errors, input, "ire");
    while (decoder.remaining()) {
        if (decoder.peek() < 128)
            decoder.emit(decoder.peek(), 1);
        else
            TRY(decoder.fail("ordinal not in range(128)", 1));
    }
    return decoder.finish(nullptr);
}

static PyBytes* encodeBelow(char32_t limit, JSValue object, const char* errors)
{
    if (JSString* string = asStr(object); string->is8Bit() && (limit == 256 || isASCII(string)))
        return newBytes(asciiView(string));
    Encoder encoder(limit == 256 ? "latin-1" : "ascii", errors, "sirbxe", object, limit == 256 ? "ordinal not in range(256)" : "ordinal not in range(128)");
    return encoder.run([&](char32_t c, bool shouldWrite) {
        if (c < limit && shouldWrite)
            encoder.output.append(c);
        return c < limit;
    }, limit);
}
PyBytes* encodeASCII(JSValue string, const char* errors) { return encodeBelow(128, string, errors); }
PyBytes* encodeLatin1(JSValue string, const char* errors) { return encodeBelow(256, string, errors); }

// UTF-16 and UTF-32

static const char* wideName(int size, int byteOrder) { return std::array { "utf-16-le", "utf-16", "utf-16-be", "utf-32-le", "utf-32", "utf-32-be" }[(size == 4) * 3 + 1 + std::clamp(byteOrder, -1, 1)]; }

template<typename From, typename To> static void copyUnits(const From* from, size_t count, To* to, bool swaps)
{
    for (size_t i = 0; i < count; ++i) {
        To unit = WTF::unalignedLoad<From>(from + i);
        WTF::unalignedStore(to + i, swaps ? std::byteswap(unit) : unit);
    }
}

static JSString* decodeValidUnits(int size, Bytes input, bool isBigEndian)
{
    auto with = [&]<typename T>(bool (*validate)(const T*, size_t)) -> JSString* {
        Vector<T, 128> units;
        TRY(units.tryGrow(input.size() / size));
        copyUnits(reinterpret_cast<const T*>(input.data()), units.size(), units.begin(), isBigEndian);
        TRY(validate(units.begin(), units.size()));
        if constexpr (sizeof(T) == 2)
            TRY_OR(return newStr(String(units.span())), simdutf::count_utf16(units.begin(), units.size()) == units.size());
        return newStr(units.span());
    };
    return size == 2 ? with(+[](const char16_t* units, size_t count) { return simdutf::validate_utf16(units, count); }) : with(+[](const char32_t* units, size_t count) { return simdutf::validate_utf32(units, count); });
}

static JSString* decodeWide(int size, Bytes input, const char* errors, int& byteOrder, ssize* consumed)
{
    bool hasMark = !byteOrder && std::ssize(input) >= size && (byteOrder = (readUnit(input.data(), size, true) == 0xfeff) - (readUnit(input.data(), size, false) == 0xfeff));
    if (JSString* result = input.size() % size ? nullptr : decodeValidUnits(size, input.subspan(hasMark * size), byteOrder > 0); result || hasError())
        return consumed && (*consumed = input.size()), result;
    Decoder decoder(wideName(size, byteOrder ?: -1), errors, input);
    decoder.position = hasMark ? size : 0;
    auto unit = [&](int index) { return readUnit(decoder.input.data() + decoder.position + index * size, size, byteOrder > 0); };
    while (ssize remaining = decoder.remaining()) {
        bool isPair = size == 2 && remaining >= 2 && U16_IS_LEAD(unit(0));
        if (remaining < (isPair ? 4 : size)) {
            if (consumed)
                break;
            TRY(decoder.fail(isPair ? "unexpected end of data" : "truncated data", remaining));
        } else if (isPair && U16_IS_TRAIL(unit(1)))
            decoder.emit(U16_GET_SUPPLEMENTARY(unit(0), unit(1)), 4);
        else if (char32_t c = unit(0); c <= maxCodePoint && !isSurrogate(c))
            decoder.emit(c, size);
        else
            TRY(decoder.fail(isPair ? "illegal UTF-16 surrogate" : size == 2 ? "illegal encoding" : c > maxCodePoint ? "code point not in range(0x110000)" : "code point in surrogate code point range(0xd800, 0xe000)", size));
    }
    return decoder.finish(consumed);
}

static PyBytes* encodeWide(int size, JSValue string, const char* errors, int byteOrder)
{
    auto copy = [&](auto characters, auto mark) -> PyBytes* {
        PyBytes* result = TRY(newBytes((characters.size() + !byteOrder) * size));
        auto* units = reinterpret_cast<decltype(mark)*>(result->data());
        return copyUnits(&mark, !byteOrder, units, false), copyUnits(characters.data(), characters.size(), units + !byteOrder, byteOrder > 0), result;
    };
    KeptString kept { asStr(string) };
    if (StringView text = view(kept.string); text.is8Bit() || simdutf::validate_utf16(text.span16().data(), text.length()))
        return size == 4 ? Str(string).visit([&](auto characters) { return copy(characters, U'\xfeff'); }) : text.is8Bit() ? copy(text.span8(), u'\xfeff') : copy(text.span16(), u'\xfeff');
    Encoder encoder(wideName(size, size == 2 || byteOrder == -1 ? byteOrder : byteOrder == 1), errors, "", string, "surrogates not allowed", size);
    auto put = [&](char32_t c, bool) {
        if (isSurrogate(c))
            return false;
        if (size == 2 && c > 0xffff)
            appendUnit(encoder.output, U16_LEAD(std::exchange(c, U16_TRAIL(c))), 2, byteOrder > 0);
        appendUnit(encoder.output, c, size, byteOrder > 0);
        return true;
    };
    if (!byteOrder)
        put(0xfeff, true);
    return encoder.run(put);
}
PyBytes* encodeUTF16(JSValue string, const char* errors, int byteOrder) { return encodeWide(2, string, errors, byteOrder); }
PyBytes* encodeUTF32(JSValue string, const char* errors, int byteOrder) { return encodeWide(4, string, errors, byteOrder); }

// UTF-7

constexpr std::string_view base64Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static JSString* decodeUTF7(Bytes input, const char* errors, ssize* consumed)
{
    Decoder decoder("utf7", errors, input);
    while (decoder.remaining()) {
        if (char32_t c = decoder.peek(); c != '+' || (decoder.remaining() > 1 && !base64Alphabet.contains(decoder.peek(1)))) {
            if (c == '+' ? decoder.peek(1) == '-' : c < 128)
                decoder.emit(c, 1 + (c == '+'));
            else
                TRY(decoder.fail(c == '+' ? "ill-formed sequence" : "unexpected special character", 1 + (c == '+')));
            continue;
        }
        if (consumed && textOf(decoder.input).find_first_not_of(base64Alphabet, decoder.position) == std::string_view::npos)
            break;
        ssize start = decoder.position++;
        unsigned bits = 0;
        char32_t buffer = 0;
        char32_t surrogate = 0;
        for (; decoder.remaining() && base64Alphabet.contains(decoder.peek()); ++decoder.position) {
            buffer = buffer << 6 | base64Alphabet.find(decoder.peek());
            if ((bits += 6) < 16)
                continue;
            char32_t c = buffer >> (bits -= 16);
            buffer &= (1 << bits) - 1;
            if (surrogate && U16_IS_TRAIL(c))
                c = U16_GET_SUPPLEMENTARY(surrogate, c);
            else if (surrogate)
                decoder.output.append(surrogate);
            if (!(surrogate = U16_IS_LEAD(c) ? c : 0))
                decoder.output.append(c);
        }
        if (!decoder.remaining())
            TRY(!(surrogate || bits >= 6 || buffer) || decoder.fail("unterminated shift sequence", start, decoder.position));
        else if (bits >= 6 || buffer)
            TRY(decoder.fail(bits >= 6 ? "partial character in shift sequence" : "non-zero padding bits in shift sequence", start, decoder.position + 1));
        else {
            decoder.output.appendRepeated(surrogate, surrogate && decoder.peek() < 128);
            decoder.position += decoder.peek() == '-';
        }
    }
    return decoder.finish(consumed);
}

static PyBytes* encodeUTF7(JSString* string)
{
    BytesBuilder output;
    bool isShifted = false;
    unsigned bits = 0;
    uint64_t buffer = 0;
    auto unshift = [&](bool needsDash) {
        if (bits)
            output.append(base64Alphabet[buffer << (6 - std::exchange(bits, 0)) & 63]);
        output.appendRepeated('-', std::exchange(isShifted, false) && needsDash);
    };
    for (char32_t c : Str(string)) {
        if ((c >= ' ' && c < '~' && c != '+' && c != '\\') || c == '\t' || c == '\n' || c == '\r') {
            unshift(c == '-' || base64Alphabet.contains(c));
            output.append(c);
        } else if (c == '+' && !isShifted)
            output.append("+-");
        else {
            output.appendRepeated('+', !std::exchange(isShifted, true));
            buffer = c > 0xffff ? (buffer << 16 | U16_LEAD(c)) << 16 | U16_TRAIL(c) : buffer << 16 | c;
            for (bits += c > 0xffff ? 32 : 16; bits >= 6;)
                output.append(base64Alphabet[buffer >> (bits -= 6) & 63]);
        }
    }
    unshift(true);
    return output.finish();
}

// Escapes

static int simpleEscape(char c)
{
    size_t index = std::string_view("\\'\"bftnrva").find(c);
    return index == std::string_view::npos ? -1 : "\\'\"\b\f\t\n\r\v\a"[index];
}

static int octalEscape(Bytes input, ssize& position)
{
    int result = 0;
    for (ssize end = std::min<ssize>(position + 3, input.size()); position < end && isASCIIOctalDigit(input[position]);)
        result = result << 3 | (input[position++] - '0');
    return result;
}

static JSString* decodeEscapes(bool isRaw, Bytes input, const char* errors, ssize* consumed, ssize& firstInvalid, int& invalidCharacter)
{
    Decoder decoder(isRaw ? "rawunicodeescape" : "unicodeescape", errors, input);
    ssize& position = decoder.position;
    while (decoder.remaining()) {
        if (decoder.peek() != '\\' || (isRaw && decoder.remaining() == 1 && !consumed)) {
            decoder.emit(decoder.peek(), 1);
            continue;
        }
        ssize start = position++;
        const char* message = "\\ at end of string";
        bool isComplete = false;
        if (decoder.remaining()) {
            char32_t c = decoder.peek();
            if (int count = c == 'U' ? 8 : c == 'u' ? 4 : c == 'x' && !isRaw ? 2 : 0) {
                message = c == 'U' ? "truncated \\UXXXXXXXX escape" : c == 'u' ? "truncated \\uXXXX escape" : "truncated \\xXX escape";
                for (c = 0, ++position; count && decoder.remaining() && isASCIIHexDigit(decoder.peek()); --count)
                    c = c << 4 | toASCIIHexValue(decoder.input[position++]);
                if ((isComplete = !count))
                    message = c <= maxCodePoint ? nullptr : isRaw ? "\\Uxxxxxxxx out of range" : "illegal Unicode character";
            } else if (c == 'N' && !isRaw) {
                TRY(loadCharacterNames() || (clearError(), raise(ty().UnicodeError, "\\N escapes not supported (can't load unicodedata module)")));
                message = "malformed \\N character escape";
                if (++position, decoder.remaining() && decoder.peek() == '{') {
                    position = std::min(textOf(decoder.input).find('}', position), decoder.input.size());
                    if ((isComplete = decoder.remaining() && position > start + 3)) {
                        c = Unicode::characterNamed(textOf(decoder.input).substr(start + 3, position++ - start - 3)).value_or(~0);
                        message = c <= maxCodePoint ? nullptr : "unknown Unicode character name";
                    }
                }
            } else if (c == '\n' && !isRaw) {
                ++position;
                continue;
            } else {
                message = nullptr;
                bool isOctal = !isRaw && isASCIIOctalDigit(c);
                int value = isOctal ? octalEscape(decoder.input, position) : isRaw ? -1 : simpleEscape(c);
                position += !isOctal;
                decoder.output.appendRepeated('\\', value < 0);
                c = value < 0 ? c : value;
                if (!isValidIndex(value, 256) && firstInvalid < 0) {
                    firstInvalid = start + 1;
                    invalidCharacter = c;
                }
            }
            if (!message) {
                decoder.output.append(c);
                continue;
            }
        }
        if (consumed && !isComplete && !decoder.remaining()) {
            *consumed = start;
            break;
        }
        TRY(decoder.fail(message, start, position));
    }
    return decoder.output.finish();
}

JSString* decodeUnicodeEscape(Bytes input, const char* errors, ssize* consumed, ssize& firstInvalid, int* invalidCharacter)
{
    int ignored;
    return decodeEscapes(false, input, errors, consumed, firstInvalid, invalidCharacter ? *invalidCharacter : ignored);
}

JSString* decodeRawUnicodeEscape(Bytes input, const char* errors, ssize* consumed)
{
    ssize firstInvalid = 0;
    int ignored;
    return decodeEscapes(true, input, errors, consumed, firstInvalid, ignored);
}

PyBytes* decodeBytesEscape(Bytes input, const char* errors, ssize& firstInvalid)
{
    BytesBuilder output;
    for (ssize i = 0, size = input.size(); i < size;) {
        if (input[i++] != '\\')
            output.append(input[i - 1]);
        else if (i == size)
            return valueError("Trailing \\ in string");
        else if (input[i] == '\n')
            ++i;
        else if (input[i] != 'x') {
            ssize start = i;
            int value = isASCIIOctalDigit(input[i]) ? octalEscape(input, i) : simpleEscape(input[i]);
            i += i == start && value >= 0;
            output.append(value < 0 ? '\\' : value);
            if (!isValidIndex(value, 256) && firstInvalid < 0)
                firstInvalid = start;
        } else if (i + 2 < size && isASCIIHexDigit(input[i + 1]) && isASCIIHexDigit(input[i + 2])) {
            output.append(toASCIIHexValue(input[i + 1], input[i + 2]));
            i += 3;
        } else {
            if (!errors || isNamed(errors, "strict"))
                return valueError("invalid \\x escape at position %zd", i - 1);
            if (!isNamed(errors, "replace") && !isNamed(errors, "ignore"))
                return valueError("decoding error; unknown error handling code: %.400s", errors);
            output.appendRepeated('?', *errors == 'r');
            i += 1 + (i + 1 < size && isASCIIHexDigit(input[i + 1]));
        }
    }
    return output.finish();
}

static PyBytes* encodeEscapes(JSString* string, bool isRaw, char quote = '\\')
{
    StrBuilder builder;
    for (char32_t c : Str(string)) {
        builder.appendRepeated('\\', !isRaw && (c == '\\' || c == static_cast<char32_t>(quote)));
        if (isRaw ? c < 256 : isASCIIPrintable(c))
            builder.append(c);
        else if (c == '\t' || c == '\n' || c == '\r')
            builder.append(c == '\t' ? "\\t" : c == '\n' ? "\\n" : "\\r");
        else
            builder.appendEscape(c);
    }
    return encodeLatin1(TRY(builder.finish()));
}
PyBytes* encodeRawUnicodeEscape(JSString* string) { return encodeEscapes(string, true); }

static bool warnInvalidEscape(const char* prefix, int c)
{
    return deprecationWarning(c > 0xff ? "%s\"\\%o\" is an invalid octal escape sequence. Such sequences will not work in the future. " : "%s\"\\%c\" is an invalid escape sequence. Such sequences will not work in the future. ", prefix, c);
}

// Character maps

struct PyEncodingMap : PyObject {
    PY_CELL(PyEncodingMap, PyObject)
    int lookup(char32_t c) const
    {
        auto* found = std::upper_bound(entries, entries + count, c << 8 | 0xff) - 1;
        return *found >> 8 == c ? *found & 0xff : -1;
    }
    char32_t entries[256]; // Sorted: character << 8 | byte.
    int count { 0 };
};
PY_TYPE(EncodingMap, "EncodingMap", PyEncodingMap, object)
DEF(EncodingMap, size)(PyEncodingMap* self)
{
    auto blocks = [&](int shift) { return std::ranges::distance(std::span(self->entries + 1, self->count - 1) | std::views::chunk_by([&](char32_t a, char32_t b) { return a >> shift == b >> shift; })); };
    return pyInt(63 + 16 * blocks(19) + 128 * blocks(15));
}

static JSValue mapped(JSValue mapping, char32_t c)
{
    Maybe result = getOptionalItem(mapping, pyInt(c));
    return result ? orNone(*result) : noneIf(swallow(ty().LookupError));
}

static JSString* decodeCharmap(Bytes input, const char* errors, JSValue mapping)
{
    Decoder decoder("charmap", errors, input);
    Str table = mapping.isString() ? Str(mapping) : Str();
    for (PoolMark mark; decoder.remaining(); mark.reset()) {
        int64_t c = decoder.peek() < table.size() ? table[decoder.peek()] : 0xfffe;
        if (JSValue item = table ? None : TRY(mapped(mapping, decoder.peek())); isInt(item)) {
            if (!isValidIndex(c = clampToInt64(item), maxCodePoint + 1))
                return typeError("character mapping must be in range(0x110000)");
        } else if (isStr(item) && !equalStrings(asStr(item), characterStr(c))) {
            decoder.output.append(asStr(item));
            ++decoder.position;
            continue;
        } else if (!isNone(item) && !isStr(item))
            return typeError("character mapping must return integer, None or str");
        if (c != 0xfffe)
            decoder.emit(c, 1);
        else
            TRY(decoder.fail("character maps to <undefined>", 1));
    }
    return decoder.finish(nullptr);
}

static PyBytes* encodeCharmap(JSValue string, const char* errors, JSValue mapping)
{
    Encoder encoder("charmap", errors, "sirx", string, "character maps to <undefined>");
    auto* map = isExactly(mapping, TYPE(EncodingMap)) ? as<PyEncodingMap>(mapping) : nullptr;
    return encoder.run([&](char32_t c, bool shouldWrite) -> Truth {
        int byte = map ? map->lookup(c) : -1;
        JSValue item = !map ? TRY(mapped(mapping, c)) : byte < 0 ? None : jsNumber(byte);
        if (isNone(item))
            return false;
        if (isInt(item) ? !isValidIndex(clampToInt64(item), 256) : !isBytes(item))
            return typeError(isInt(item) ? "character mapping must be in range(256)" : "character mapping must return integer, bytes or None, not %.400s", item);
        if (shouldWrite)
            isInt(item) ? encoder.output.append(clampToInt64(item)) : encoder.output.append(as<PyBytes>(item)->span());
        return true;
    }, maxCodePoint + 1);
}

// The registry

static PyDict* searchCache() { return asDict(UNTIL(EndOfCodecCache, newDict())); }
static PyList* searchPath() { return asList(UNTIL(EndOfCodecSearch, newList())); }

JSValue lookupCodec(const char* encoding)
{
    std::string normalized(encoding);
    std::ranges::transform(normalized, normalized.begin(), [](char c) { return c == ' ' ? '-' : toASCIILower(c); });
    JSString* name = newStr(normalized);
    if (JSValue cached = searchCache()->get(name))
        return cached;
    if (!TRY(searchPath())->size())
        return raise(ty().LookupError, "no codec search functions registered: can't find encoding");
    FOR_EACH(function, searchPath()) {
        if (JSValue result = TRY(call(function, name)); !isNone(result))
            return isTuple(result) && asTuple(result)->size() == 4 ? searchCache()->setDefault(name, result) : typeError("codec search functions must return 4-tuples");
    }
    return raise(ty().LookupError, "unknown encoding: %s", encoding);
}

JSValue lookupTextEncoding(const char* encoding, const char* alternateCommand)
{
    JSValue codec = TRY(lookupCodec(encoding));
    if (JSValue isText = TRY(getOptionalAttr(codec, ID(_is_text_encoding))); !isText || TRY(isTrue(isText)))
        return codec;
    return raise(ty().LookupError, alternateCommand ? "'%.400s' is not a text encoding; use %s to handle arbitrary codecs" : "'%.400s' is not a text encoding", encoding, alternateCommand);
}

static JSValue callCodec(JSValue codec, bool isDecoding, JSValue object, const char* encoding, const char* errors)
{
    JSValue function = asTuple(TRY(codec))->at(isDecoding);
    JSValue result = errors ? call(function, object, newStr(errors)) : call(function, object);
    if (!result)
        return noteError("%s with '%s' codec failed", isDecoding ? "decoding" : "encoding", encoding);
    return isTuple(result) && asTuple(result)->size() == 2 ? asTuple(result)->at(0) : typeError(isDecoding ? "decoder must return a tuple (object,integer)" : "encoder must return a tuple (object, integer)");
}
JSValue codecEncode(JSValue object, const char* encoding, const char* errors) { return callCodec(lookupCodec(encoding), false, object, encoding, errors); }
JSValue codecDecode(JSValue object, const char* encoding, const char* errors) { return callCodec(lookupCodec(encoding), true, object, encoding, errors); }

bool checkEncodingAndErrors(const char* encoding, const char* errors) { return !rt().config.devMode || rt().isFinalizing || ((!encoding || SUCCEEDS(lookupCodec(encoding))) && (!errors || lookupErrorHandler(errors))); }

static std::string normalizeEncoding(const char* encoding)
{
    std::string result;
    for (bool afterPunctuation = false; char c = *encoding++;) {
        bool isKept = isASCIIAlphanumeric(c) || c == '.';
        if (isKept)
            result.append(afterPunctuation && !result.empty(), '_').push_back(c);
        afterPunctuation = !isKept;
    }
    return result;
}

enum Shortcut { NoShortcut, UTF8, UTF16, ASCII, UTF32, Latin1 };
static Shortcut shortcutFor(const char* encoding)
{
    if (!encoding || !strcmp(encoding, "utf-8"))
        return UTF8;
    static constexpr std::pair<const char*, Shortcut> names[] = { { "utf_8", UTF8 }, { "utf8", UTF8 }, { "ascii", ASCII }, { "latin_1", Latin1 }, { "latin1", Latin1 }, { "iso_8859_1", Latin1 },
        { "iso8859_1", Latin1 }, { "us_ascii", ASCII }, { "utf_16", UTF16 }, { "utf16", UTF16 }, { "utf_32", UTF32 }, { "utf32", UTF32 } };
    for (std::string normalized = normalizeEncoding(encoding); auto [name, shortcut] : names) {
        if (equalIgnoringASCIICase(name, normalized.c_str()))
            return shortcut;
    }
    return NoShortcut;
}

static JSValue decodeToObject(Bytes input, const char* encoding, const char* errors)
{
    TRY(checkEncodingAndErrors(encoding, errors));
    int byteOrder = 0;
    if (Shortcut shortcut = input.empty() ? Latin1 : shortcutFor(encoding))
        return shortcut == UTF8 ? decodeUTF8(input, errors) : shortcut == ASCII ? decodeASCII(input, errors) : shortcut == Latin1 ? decodeLatin1(input) : decodeWide(shortcut, input, errors, byteOrder, nullptr);
    JSValue result = TRY(callCodec(lookupTextEncoding(encoding, "codecs.decode()"), true, TRY(newMemoryView(TRY(newBytes(input)))), encoding, errors));
    if (!isStr(result))
        return typeError("'%.400s' decoder returned '%.400s' instead of 'str'; use codecs.decode() to decode to arbitrary types", encoding, result);
    return asStr(result)->length() <= 1 && asStr(result)->is8Bit() ? asStr(result) : result;
}
JSString* decode(Bytes input, const char* encoding, const char* errors) { return asStr(TRY(decodeToObject(input, encoding, errors))); }

JSValue decodeObject(JSValue object, const char* encoding, const char* errors)
{
    if (isStr(object))
        return typeError("decoding str is not supported");
    if (isBytes(object))
        return decodeToObject(as<PyBytes>(object)->span(), encoding, errors);
    Buffer buffer;
    return buffer.acquire(object) ? decodeToObject(buffer.span(), encoding, errors) : typeError("decoding to str: need a bytes-like object, %.80s found", object);
}

PyBytes* encode(JSValue string, const char* encoding, const char* errors)
{
    TRY(checkEncodingAndErrors(encoding, errors));
    if (Shortcut shortcut = shortcutFor(encoding))
        return shortcut == UTF8 ? encodeUTF8(string, errors) : shortcut == ASCII ? encodeASCII(string, errors) : shortcut == Latin1 ? encodeLatin1(string, errors) : encodeWide(shortcut, string, errors, 0);
    JSValue result = TRY(callCodec(lookupTextEncoding(encoding, "codecs.encode()"), false, string, encoding, errors));
    if (!isByteArray(result))
        return isBytes(result) ? as<PyBytes>(result) : typeError("'%.400s' encoder returned '%.400s' instead of 'bytes'; use codecs.encode() to encode to arbitrary types", encoding, result);
    TRY(warn(ty().RuntimeWarning, format("encoder %s returned bytearray instead of bytes; use codecs.encode() to encode to arbitrary types", encoding)));
    return newBytes(as<PyByteArray>(result)->span());
}

static JSValue withLength(JSValue result, const ssize& length) { return tupleOf(TRY(result), pyInt(length)); }
static JSValue encoded(JSValue result, JSValue text) { return withLength(result, strLength(asStr(text))); }
static JSValue decoded(JSString* (*function)(Bytes, const char*, ssize*), Buffer& data, const char* errors, bool isFinal) { return withLength(function(data.span(), errors, isFinal ? nullptr : &data.length), data.length); }
static JSValue decodedWide(int size, Buffer& data, const char* errors, bool isFinal, int byteOrder, bool reportsByteOrder = false)
{
    JSValue result = TRY(decodeWide(size, data.span(), errors, byteOrder, isFinal ? nullptr : &data.length));
    return reportsByteOrder ? tupleOf(result, pyInt(data.length), pyInt(byteOrder)) : withLength(result, data.length);
}

PY_MODULE(codecs, "_codecs")(PyModule*) { return true; }
DEF(codecs, register)(JSValue function) { return isCallable(function) ? noneIf(TRY(searchPath())->append(function)) : typeError("argument must be callable"); }
DEF(codecs, unregister)(JSValue function)
{
    Values functions = TRY(searchPath())->span();
    ssize i = std::ranges::find(functions, function) - functions.begin();
    if (i < std::ssize(functions))
        searchCache()->clear();
    return noneIf(searchPath()->replace(i, i + 1, { }));
}
DEF(codecs, lookup)(CString encoding) { return lookupCodec(encoding); }
DEF(codecs, encode)(JSValue object, CString encoding, CString errors /* = { } */) { return codecEncode(object, encoding, errors); }
DEF(codecs, decode)(JSValue object, CString encoding, CString errors /* = { } */) { return codecDecode(object, encoding, errors); }
DEF(codecs, register_error)(CString name, JSValue handler) { return isCallable(handler) ? noneIf(errorRegistry()->set(newStr(name.data()), handler)) : typeError("handler must be callable"); }
DEF(codecs, lookup_error)(CString name) { return lookupErrorHandler(name); }
DEF(codecs, _unregister_error)(CString name)
{
    if (std::ranges::any_of(builtinHandlers, [&](auto& entry) { return name == entry.first; }))
        return valueError("cannot un-register built-in error handler '%s'", name);
    return pyBool(!!TRY(errorRegistry()->pop(newStr(name.data()))));
}
DEF(codecs, _normalize_encoding)(StrObject encoding) { return newStr(normalizeEncoding(TRY(utf8(encoding)))); }
DEF(codecs, escape_encode)(PyBytes* data, CString) { return withLength(encodeEscapes(TRY(decodeLatin1(data->span())), false, '\''), data->size()); }
PyBytes* decodeBytesEscape(Bytes data, const char* errors)
{
    ssize invalid = -1;
    PyBytes* result = TRY(decodeBytesEscape(data, errors, invalid));
    TRY(invalid < 0 || warnInvalidEscape("b", isASCIIOctalDigit(data[invalid]) ? octalEscape(data, invalid) : data[invalid]));
    return result;
}
DEF(codecs, escape_decode)(TextOrBuffer& data, CString errors) { return withLength(decodeBytesEscape(data.span(), errors), data.length); }
DEF(codecs, unicode_escape_decode)(TextOrBuffer& data, CString errors, bool isFinal)
{
    ssize invalid = -1;
    int invalidCharacter;
    JSValue result = TRY(decodeUnicodeEscape(data.span(), errors, isFinal ? nullptr : &data.length, invalid, &invalidCharacter));
    TRY(invalid < 0 || warnInvalidEscape("", invalidCharacter));
    return withLength(result, data.length);
}
DEF(codecs, raw_unicode_escape_decode)(TextOrBuffer& data, CString errors, bool isFinal) { return decoded(decodeRawUnicodeEscape, data, errors, isFinal); }
DEF(codecs, utf_7_decode)(Buffer& data, CString errors, bool isFinal) { return decoded(decodeUTF7, data, errors, isFinal); }
DEF(codecs, utf_8_decode)(Buffer& data, CString errors, bool isFinal) { return decoded(decodeUTF8, data, errors, isFinal); }
DEF(codecs, utf_16_decode)(Buffer& data, CString errors, bool isFinal) { return decodedWide(2, data, errors, isFinal, 0); }
DEF(codecs, utf_16_encode)(StrObject text, CString errors, int byteOrder) { return encoded(encodeWide(2, text, errors, byteOrder), text); }
DEF(codecs, utf_16_le_decode)(Buffer& data, CString errors, bool isFinal) { return decodedWide(2, data, errors, isFinal, -1); }
DEF(codecs, utf_16_le_encode)(StrObject text, CString errors) { return encoded(encodeWide(2, text, errors, -1), text); }
DEF(codecs, utf_16_be_decode)(Buffer& data, CString errors, bool isFinal) { return decodedWide(2, data, errors, isFinal, 1); }
DEF(codecs, utf_16_be_encode)(StrObject text, CString errors) { return encoded(encodeWide(2, text, errors, 1), text); }
DEF(codecs, utf_16_ex_decode)(Buffer& data, CString errors, int byteOrder, bool isFinal) { return decodedWide(2, data, errors, isFinal, byteOrder, true); }
DEF(codecs, utf_32_decode)(Buffer& data, CString errors, bool isFinal) { return decodedWide(4, data, errors, isFinal, 0); }
DEF(codecs, utf_32_encode)(StrObject text, CString errors, int byteOrder) { return encoded(encodeWide(4, text, errors, byteOrder), text); }
DEF(codecs, utf_32_le_decode)(Buffer& data, CString errors, bool isFinal) { return decodedWide(4, data, errors, isFinal, -1); }
DEF(codecs, utf_32_le_encode)(StrObject text, CString errors) { return encoded(encodeWide(4, text, errors, -1), text); }
DEF(codecs, utf_32_be_decode)(Buffer& data, CString errors, bool isFinal) { return decodedWide(4, data, errors, isFinal, 1); }
DEF(codecs, utf_32_be_encode)(StrObject text, CString errors) { return encoded(encodeWide(4, text, errors, 1), text); }
DEF(codecs, utf_32_ex_decode)(Buffer& data, CString errors, int byteOrder, bool isFinal) { return decodedWide(4, data, errors, isFinal, byteOrder, true); }
DEF(codecs, latin_1_decode)(Buffer& data, CString) { return withLength(decodeLatin1(data.span()), data.length); }
DEF(codecs, ascii_decode)(Buffer& data, CString errors) { return withLength(decodeASCII(data.span(), errors), data.length); }
DEF(codecs, charmap_decode)(Buffer& data, CString errors, JSValue mapping) { return withLength(isNone(mapping) ? decodeLatin1(data.span()) : decodeCharmap(data.span(), errors, mapping), data.length); }
DEF(codecs, readbuffer_encode)(TextOrBuffer& data, CString) { return withLength(newBytes(data.span()), data.length); }
DEF(codecs, utf_7_encode)(JSString* text, CString) { return encoded(encodeUTF7(text), text); }
DEF(codecs, utf_8_encode)(StrObject text, CString errors) { return encoded(encodeUTF8(text, errors), text); }
DEF(codecs, unicode_escape_encode)(JSString* text, CString) { return encoded(encodeEscapes(text, false), text); }
DEF(codecs, raw_unicode_escape_encode)(JSString* text, CString) { return encoded(encodeRawUnicodeEscape(text), text); }
DEF(codecs, latin_1_encode)(StrObject text, CString errors) { return encoded(encodeLatin1(text, errors), text); }
DEF(codecs, ascii_encode)(StrObject text, CString errors) { return encoded(encodeASCII(text, errors), text); }
DEF(codecs, charmap_encode)(StrObject text, CString errors, JSValue mapping) { return encoded(isNone(mapping) ? encodeLatin1(text, errors) : encodeCharmap(text, errors, mapping), text); }
DEF(codecs, charmap_build)(Str table)
{
    if (!table.size())
        return typeError("bad argument type for built-in operation");
    table = table.substring(0, 256);
    if (table[0] || table.reverseFind(0) || table.maxCharacter() > 0xffff) {
        PyDict* result = newDict();
        for (ssize i = 0; i < table.size(); ++i)
            TRY(result->set(pyInt(table[i]), pyInt(i)));
        return result;
    }
    auto* map = make<PyEncodingMap>(TYPE(EncodingMap));
    for (ssize i = 0; i < table.size(); ++i) {
        if (table[i] != 0xfffe)
            map->entries[map->count++] = table[i] << 8 | i;
    }
    std::sort(map->entries, map->entries + map->count);
    return map;
}

#include "PyCodecs.inc"

} // namespace JSC::Py
