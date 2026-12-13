#pragma once

#include "PyRuntime.h"

namespace JSC::Py {

inline JSString* asStr(JSValue);
ALWAYS_INLINE StringImpl* implOf(JSString* string)
{
    if (string->isRope()) [[unlikely]]
        return string->tryGetValue()->impl() ?: (WTFCrash(), nullptr);
    return string->getValueImpl();
}
struct KeptString {
    ~KeptString() { ensureStillAliveHere(string); }
    JSString* string;
};
ALWAYS_INLINE StringView view(JSString* string, KeptString&& untilEndOfExpression = { }) { return *implOf(untilEndOfExpression.string = string); }
ALWAYS_INLINE AtomStringImpl* atomOf(JSString* string) { return string->isDefinitelyAtom() ? static_cast<AtomStringImpl*>(string->getValueImpl()) : string->toAtomString(global()).data; }
inline bool equalStrings(JSString* a, JSString* b) { return a == b || (a->length() == b->length() && WTF::equal(*implOf(a), *implOf(b))); }
inline bool equalStrings(JSString* a, const char* ascii) { return (!a->length() || view(a)[0] == static_cast<uint8_t>(*ascii)) && view(a) == StringView::fromLatin1(ascii); }
int compareStrings(JSString*, JSString*);
using WTF::isASCII;
inline bool isASCII(JSString* string) { return view(string).containsOnlyASCII(); }

inline std::string_view asciiView(JSString* eightBit, KeptString&& untilEndOfExpression = { }) { return std::string_view(byteCast<char>(view(eightBit, WTF::move(untilEndOfExpression)).span8())); }
inline bool isSpaceByte(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
inline std::string_view trimSpaces(std::string_view text)
{
    text.remove_prefix(std::ranges::find_if_not(text, isSpaceByte) - text.begin());
    text.remove_suffix(std::find_if_not(text.rbegin(), text.rend(), isSpaceByte) - text.rbegin());
    return text;
}

constexpr char32_t maxCodePoint = 0x10ffff;
JSString* newStr(std::span<const Latin1Character>);
JSString* newStr(std::span<const char16_t> withoutSurrogates);
JSString* newStr(std::span<const char32_t>);
JSString* newStr(std::string_view utf8); // Trusted text: errors are replaced.
inline JSString* newStr(const char* utf8) { return newStr(std::string_view(utf8)); }
inline JSString* newStr(const String& string) { return jsString(vm(), string); }
inline JSValue newStrOrNone(const char* utf8) { return utf8 ? JSValue(newStr(utf8)) : None; }
JSString* characterStr(char32_t);
constexpr uint8_t isInternedFlag = OverridesGetPrototype;
JSString* internSlow(JSString*);
ALWAYS_INLINE JSString* intern(JSString* string) { return lifeOf(string) & isInternedFlag ? string : internSlow(string); }
JSString* intern(std::span<const Latin1Character>);
JSString* intern(AtomStringImpl*);
JSString* intern(StringView);
void forgetDeadInternedStrings();
bool isInterned(JSString*);
void replaceContents(JSString* unshared, const String&);
inline JSString* intern(const char* ascii) { return intern(StringView::fromLatin1(ascii)); }
JSString* concat(JSString*, JSString*);
JSValue join(JSString* separator, Values);
JSValue join(JSString* separator, JSValue iterable);

namespace Unicode {
bool isXIDStart(char32_t);
bool isXIDContinue(char32_t);
bool isPrintable(char32_t);
bool isNonASCIISpace(char32_t);
inline bool isSpace(char32_t c) { return c <= ' ' ? 0x1f0003e00ULL >> c & 1 : c >= 0x85 && isNonASCIISpace(c); }
inline bool isLineBreak(char32_t c) { return c < ' ' ? 0x70003c00 >> c & 1 : c == 0x85 || (c | 1) == 0x2029; }
bool isAlpha(char32_t);
bool isLower(char32_t);
bool isUpper(char32_t);
bool isTitle(char32_t);
bool isCased(char32_t);
bool isCaseIgnorable(char32_t);
bool isNumeric(char32_t);
bool isAlphanumeric(char32_t);
int decimalValue(char32_t); // -1 if none.
int digitValue(char32_t);
double numericValue(char32_t);
char32_t toLower(char32_t);
char32_t toUpper(char32_t);
std::optional<char32_t> characterNamed(std::string_view);
std::string nameOf(char32_t);
}

class StrBuilder;

// A string as an array of code points.
class Str {
public:
    Str() = default;
    Str(JSValue value) : Str(asStr(value)) { }
    ALWAYS_INLINE Str(JSString* string)
        : m_string(string)
    {
        StringImpl* impl = implOf(string);
        m_size = impl->length();
        if (impl->is8Bit()) [[likely]]
            m_data = impl->span8().data();
        else
            initializeWide(*impl);
    }
    ~Str() { ensureStillAliveHere(m_string); }
    explicit operator bool() const { return m_string; }
    operator JSString*() const { return m_string; }
    operator JSValue() const { return m_string; }
    JSString* string() const { return m_string; }
    ssize size() const { return m_size; }
    unsigned width() const { return m_width; }
    template<typename T> std::span<const T> span() const { ASSERT(sizeof(T) == m_width); return { static_cast<const T*>(m_data), m_size }; }
    char32_t operator[](ssize i) const
    {
        ASSERT(i >= 0 && i < size());
        return m_width == 1 ? static_cast<const uint8_t*>(m_data)[i] : m_width == 2 ? static_cast<const char16_t*>(m_data)[i] : static_cast<const char32_t*>(m_data)[i];
    }
    ALWAYS_INLINE auto visit(const auto& function) const { return m_width == 1 ? function(span<Latin1Character>()) : m_width == 2 ? function(span<char16_t>()) : function(span<char32_t>()); }
    JSString* substring(ssize start, ssize end) const;
    JSString* substring(ssize start) const { return substring(start, size()); }
    ssize find(char32_t, ssize start = 0) const; // -1 if not found.
    ssize reverseFind(char32_t) const;
    ssize find(const Str&, ssize start, ssize end) const;
    char32_t maxCharacter() const;
    using Builder = StrBuilder;
    static JSValue finish(StrBuilder&);
    static bool isSpace(char32_t c) { return Unicode::isSpace(c); }
    static bool isLineBreak(char32_t c) { return Unicode::isLineBreak(c); }
    struct Iterator {
        char32_t operator*() const { return string[index]; }
        void operator++() { ++index; }
        bool operator!=(ssize end) const { return index != end; }
        const Str& string;
        ssize index;
    };
    Iterator begin() const { return { *this, 0 }; }
    ssize end() const { return size(); }

private:
    void initializeWide(StringImpl&);
    JSString* m_string { nullptr };
    const void* m_data { nullptr };
    unsigned m_size { 0 };
    unsigned m_width { 1 };
};
inline ssize strLength(JSString* string) { return string->is8Bit() ? string->length() : Str(string).size(); }

// The arguments of format(), which follows PyUnicode_FromFormat(). %s of an object is the name of its type.
struct FormatArgument {
    enum Kind : uint8_t { Signed, Unsigned, Text, String, Type, Object };
    template<std::integral T> FormatArgument(T value) : kind(std::is_signed_v<T> ? Signed : Unsigned), integer(value) { }
    template<typename T> requires(std::is_enum_v<T>) FormatArgument(T value) : kind(Signed), integer(static_cast<int64_t>(value)) { }
    FormatArgument(const char* value) : kind(Text), text(value ? value : "") { }
    FormatArgument(std::string_view value) : kind(Text), text(value) { }
    FormatArgument(const std::string& value) : kind(Text), text(value) { }
    FormatArgument(const CString& value) : FormatArgument(value.data()) { }
    FormatArgument(JSString* value) : kind(String), object(value) { }
    FormatArgument(const Str& value) : FormatArgument(value.string()) { }
    FormatArgument(PyType* value) : kind(Type), object(value) { }
    FormatArgument(JSCell* value) : kind(Object), object(value) { }
    FormatArgument(JSValue value) : kind(Object), object(value) { }
    template<typename T, typename Offset> FormatArgument(const Field<T, Offset>& field) : FormatArgument(field.get()) { }
    Kind kind;
    union {
        int64_t integer;
        std::string_view text;
        JSValue object;
    };
};
using FormatArguments = std::initializer_list<FormatArgument>;

class StrBuilder {
public:
    ALWAYS_INLINE void append(char32_t c)
    {
        if (c < 0xd800) [[likely]]
            m_builder.append(static_cast<char16_t>(c));
        else
            appendSlow(c);
    }
    void append(char c) { m_builder.append(c); }
    void append(const char* ascii) { m_builder.append(byteCast<Latin1Character>(unsafeSpan(ascii))); }
    void append(std::string_view ascii) { m_builder.append(byteCast<Latin1Character>(std::span(ascii))); }
    void append(std::span<const Latin1Character> characters) { m_builder.append(characters); }
    void append(std::span<const char16_t> withoutSurrogates) { m_builder.append(withoutSurrogates); }
    void append(std::span<const char32_t>);
    void append(JSString*);
    void append(const Str& string, ssize start, ssize end) { end - start == string.size() ? append(string.string()) : string.visit([&](auto span) { append(span.subspan(start, end - start)); }); }
    void appendRepeated(char32_t, ssize count);
    void appendEscape(char32_t);
    void appendUTF8(std::string_view);
    void appendNumber(int64_t number) { m_builder.append(number); }
    bool appendRepr(JSValue);
    bool appendStr(JSValue);
    bool appendFormatList(const char*, FormatArguments);
    template<typename... Arguments> bool appendFormat(const char* text, const Arguments&... arguments) { return appendFormatList(text, { arguments... }); }
    void reserve(ssize size) { m_builder.reserveCapacity(std::min<ssize>(size, String::MaxLength + 1LL)); }
    bool isEmpty() const { return m_builder.isEmpty(); }
    bool hasOverflowed() const { return m_builder.hasOverflowed(); }
    JSString* finish(); // Raises MemoryError if the string got too long.
    JSString* finishOrReuse() { return m_last && !hasOverflowed() && m_last->length() == m_builder.length() ? m_last : finish(); }

private:
    void appendSlow(char32_t);
    void willAppendLowSurrogate();
    StringBuilder m_builder { WTF::OverflowPolicy::RecordOverflow };
    JSString* m_last { nullptr }; // Only for a builder on the stack.
};

JSString* formatList(const char*, FormatArguments);
constexpr auto format = []<typename... Arguments>(const char* text, const Arguments&... arguments) { return formatList(text, { arguments... }); };

// Grows a bytes object.
class BytesBuilder {
public:
    void append(uint8_t byte)
    {
        if (m_size == m_capacity && !grow(1)) [[unlikely]]
            return;
        m_data[m_size++] = byte;
    }
    void append(Bytes bytes)
    {
        if (uint8_t* destination = extend(bytes.size()))
            memcpy(destination, bytes.data(), bytes.size());
    }
    void append(std::string_view text) { append(byteCast<uint8_t>(std::span(text))); }
    void appendRepeated(uint8_t byte, ssize count)
    {
        if (uint8_t* destination = count > 0 ? extend(count) : nullptr)
            memset(destination, byte, count);
    }
    uint8_t* extend(ssize count) // Null if out of memory, which finish() reports.
    {
        if (count > m_capacity - m_size && !grow(count)) [[unlikely]]
            return nullptr;
        return m_data + std::exchange(m_size, m_size + count);
    }
    void reserve(ssize count) { if (count > m_capacity - m_size) grow(count); }
    bool hasOverflowed() const { return m_failed; }
    void shrink(ssize size) { m_size = size; }
    ssize size() const { return m_size; }
    uint8_t* data() { return m_data; }
    Bytes span() const { return { m_data, static_cast<size_t>(m_size) }; }
    PyBytes* finish();

private:
    bool grow(ssize);
    uint8_t* m_data { m_inline };
    ssize m_size { 0 };
    ssize m_capacity { sizeof(m_inline) };
    PyBytes* m_object { nullptr };
    bool m_failed { false }, m_isTooLarge { false };
    uint8_t m_inline[256];
};

// Codecs. Null errors mean "strict". With `consumed`, an incomplete sequence at the end is left over.
inline Bytes bytesOf(std::string_view text) { return byteCast<uint8_t>(std::span(text)); }
inline std::string_view textOf(Bytes bytes) { return { reinterpret_cast<const char*>(bytes.data()), bytes.size() }; }
JSString* decodeUTF8(Bytes, const char* errors = nullptr, ssize* consumed = nullptr);
JSString* decodeASCII(Bytes, const char* errors = nullptr);
inline JSString* decodeLatin1(Bytes bytes) { return newStr(byteCast<Latin1Character>(bytes)); }
JSString* decodeUnicodeEscape(Bytes, const char* errors, ssize* consumed, ssize& firstInvalidEscape, int* invalidCharacter = nullptr);
JSString* decodeRawUnicodeEscape(Bytes, const char* errors, ssize* consumed = nullptr);
PyBytes* decodeBytesEscape(Bytes, const char* errors, ssize& firstInvalidEscape);
PyBytes* decodeBytesEscape(Bytes, const char* errors); // Warns about it.
JSString* decode(Bytes, const char* encoding, const char* errors);
JSValue decodeObject(JSValue, const char* encoding, const char* errors);
// The instances of subclasses are not to be unboxed.
PyBytes* encodeUTF8(JSValue, const char* errors = nullptr);
PyBytes* encodeASCII(JSValue, const char* errors = nullptr);
PyBytes* encodeLatin1(JSValue, const char* errors = nullptr);
PyBytes* encodeUTF16(JSValue, const char* errors, int byteOrder);
PyBytes* encodeUTF32(JSValue, const char* errors, int byteOrder);
PyBytes* encodeRawUnicodeEscape(JSString*);
PyBytes* encode(JSValue, const char* encoding, const char* errors);
bool checkEncodingAndErrors(const char* encoding, const char* errors); // In development mode.
std::optional<CString> utf8(JSValue);
std::optional<CString> utf8WithoutNulls(JSValue);
JSString* fsDecode(std::string_view);
PyBytes* fsEncode(JSValue);
JSValue fsPath(JSValue);
PyBytes* fsConvert(JSValue pathLike); // Rejects embedded nulls.
JSValue fsDecodePath(JSValue pathLike);
JSValue lookupCodec(const char* encoding);
JSValue lookupTextEncoding(const char* encoding, const char* alternateCommand);
JSValue lookupErrorHandler(const char* name);
JSValue codecEncode(JSValue, const char* encoding, const char* errors);
JSValue codecDecode(JSValue, const char* encoding, const char* errors);

JSString* normalizeIdentifier(JSString*);
JSString* expandTabs(JSString*, int tabSize = 8);
bool isIdentifier(JSString*);
JSString* strRepr(JSString*);
JSString* bytesRepr(Bytes);
JSValue percentFormat(JSString*, JSValue arguments, bool forBytes = false);
JSValue formatMethod(JSValue, const Args* positionalOrNull, JSValue keywords);
JSString* decodeLocaleNumeric(const char*);
JSString* digitsAndSpacesToASCII(JSString*); // 8-bit.
JSString* replace(JSString*, JSString* old, JSString* replacement, ssize count = -1);
PyList* split(JSString*, JSString* separatorOrNull, ssize maxSplits = -1);
JSString* hexOf(Bytes, char separator = 0, ssize bytesPerGroup = 0);
JSValue hexWithSeparator(Bytes, JSValue separator, ssize bytesPerGroup, bool asBytes = false);

} // namespace JSC::Py
