#include "config.h"
#include "Py.h"

#include "PyStringLib.h"
#include "WeakGCMapInlines.h"

namespace JSC::Py {

using namespace StringLib;

namespace Unicode {

using Py_UCS4 = char32_t;
struct _PyUnicode_TypeRecord {
    int upper;
    int lower;
    int title;
    uint8_t decimal;
    uint8_t digit;
    uint16_t flags;
};
#include "unicode/unicodetype_db.h"

static ALWAYS_INLINE auto& recordOf(char32_t c) { return _PyUnicode_TypeRecords[c > maxCodePoint ? 0 : index2[(index1[c >> SHIFT] << SHIFT) + (c & ((1 << SHIFT) - 1))]]; }
constexpr int extendedCase = 0x4000;
#define DEFINE(name, mask) bool name(char32_t c) { return recordOf(c).flags & mask; }
DEFINE(isAlpha, 0x1) DEFINE(isLower, 0x8) DEFINE(isTitle, 0x40) DEFINE(isUpper, 0x80) DEFINE(isXIDStart, 0x100) DEFINE(isXIDContinue, 0x200) DEFINE(isPrintable, 0x400) DEFINE(isNumeric, 0x800)
DEFINE(isCaseIgnorable, 0x1000) DEFINE(isCased, 0x2000) DEFINE(isAlphanumeric, 0x807)
#undef DEFINE
bool isNonASCIISpace(char32_t c) { return _PyUnicode_IsWhitespace(c); }
int decimalValue(char32_t c) { return recordOf(c).flags & 2 ? recordOf(c).decimal : -1; }
int digitValue(char32_t c) { return recordOf(c).flags & 4 ? recordOf(c).digit : -1; }
double numericValue(char32_t c) { return _PyUnicode_ToNumeric(c); }
static char32_t simpleMapping(char32_t c, int mapping) { return recordOf(c).flags & extendedCase ? _PyUnicode_ExtendedCase[mapping & 0xffff] : c + mapping; }
char32_t toLower(char32_t c) { return simpleMapping(c, recordOf(c).lower); }
char32_t toUpper(char32_t c) { return simpleMapping(c, recordOf(c).upper); }

static void appendMapping(StrBuilder& builder, char32_t c, int mapping)
{
    if (recordOf(c).flags & extendedCase)
        builder.append(std::span(_PyUnicode_ExtendedCase + (mapping & 0xffff), mapping >> 24));
    else
        builder.append(static_cast<char32_t>(c + mapping));
}

static void appendFolded(StrBuilder& builder, char32_t c)
{
    int lower = recordOf(c).lower;
    int count = recordOf(c).flags & extendedCase ? lower >> 20 & 7 : 0;
    appendMapping(builder, c, count ? ((lower & 0xffff) + (lower >> 24)) | count << 24 : lower);
}

} // namespace Unicode

// A lone high surrogate, k separators and a lone low surrogate are stored with k + 1 separators.
constexpr char16_t surrogateSeparator = 0xfdd0;
constexpr uint8_t hasNoSurrogatesFlag = ImplementsDefaultHasInstance;

static bool startsWithLowSurrogate(std::span<const char16_t> units)
{
    auto first = std::ranges::find_if(units, [](char16_t c) { return c != surrogateSeparator; });
    return first != units.end() && U16_IS_TRAIL(*first);
}

void replaceContents(JSString* string, const String& contents)
{
    reinterpret_cast<uint8_t*>(string)[JSCell::typeInfoFlagsOffset()] &= ~hasNoSurrogatesFlag;
    vm().heap.appendPossiblyAccessedStringFromConcurrentThreadsOrGCOwnedDataScope(string, std::exchange(*reinterpret_cast<String*>(reinterpret_cast<uint8_t*>(string) + JSString::offsetOfValue()), contents.isolatedCopy()));
}

static bool hasSurrogates(std::span<const char16_t> units) { return std::accumulate(units.begin(), units.end(), false, [](bool result, char16_t c) { return result | U16_IS_SURROGATE(c); }); }
static JSString* withoutSurrogates(JSString* string)
{
    ASSERT(!string || string->is8Bit() || string->length() > 4096 || !hasSurrogates(view(string).span16()));
    return reinterpret_cast<uint8_t*>(TRY(string))[JSCell::typeInfoFlagsOffset()] |= hasNoSurrogatesFlag, string;
}
static char32_t* roomForCharacters(size_t count) { return static_cast<char32_t*>(allocateAuxiliary(count * sizeof(char32_t)) ?: (WTFCrash(), nullptr)); }
static size_t expand(std::span<const char16_t> units, char32_t* characters)
{
    size_t count = 0;
    for (size_t i = 0; i < units.size();) {
        U16_NEXT(units, i, units.size(), characters[count]);
        i += U16_IS_LEAD(characters[count++]) && startsWithLowSurrogate(units.subspan(i));
    }
    return count;
}

StringImpl* roomAfter(VM& vm, StringImpl& start, unsigned totalLength)
{
    TRY(vm.pythonRuntime == currentRuntime);
    auto& all = rt().growingStrings;
    auto found = all.find(StringView(start).rawCharacters());
    if (found != all.end() && found->value.length == start.length() && totalLength <= found->value.room->length())
        return found->value.length = totalLength, found->value.isRecent = true, found->value.room.get();
    auto copy = [&]<typename T>(std::span<T> characters) -> StringImpl* {
        RefPtr room = TRY(StringImpl::tryCreateUninitialized(totalLength + totalLength / 4UZ, characters));
        memcpySpan(characters, start.span<T>());
        if (found != all.end() && found->value.length == start.length())
            all.remove(found);
        return all.add(characters.data(), Runtime::GrowingString { room, totalLength }).iterator->value.room.get();
    };
    return start.is8Bit() ? copy(std::span<Latin1Character>()) : copy(std::span<char16_t>());
}

// Empty if there are no surrogates.
static std::span<const char32_t> expand(StringImpl& impl)
{
    auto units = impl.span16();
    auto found = impl.isSubString() ? rt().growingStrings.find(units.data()) : rt().growingStrings.end();
    if (found == rt().growingStrings.end() || found->value.examinedLength > units.size()) {
        char32_t* characters = TRY(hasSurrogates(units) ? roomForCharacters(units.size()) : nullptr);
        return { characters, expand(units, characters) };
    }
    auto rest = units.subspan(std::exchange(found->value.examinedLength, units.size()));
    auto& expansion = found->value.expansion;
    if (expansion.empty() ? TRY(hasSurrogates(rest)) : startsWithLowSurrogate(rest))
        rest = units, expansion = { roomForCharacters(found->value.room->length()), 0 };
    return expansion = { expansion.data(), expansion.size() + expand(rest, std::to_address(expansion.end())) };
}

constexpr size_t worthKeeping = 48;
static auto& expansionNear(StringImpl& impl) { return rt().expandedStrings[(std::bit_cast<uintptr_t>(&impl) >> 5) % std::size(rt().expandedStrings)]; }
static void remember(StringImpl& impl, Runtime::Expansion expansion)
{
    auto& cached = expansionNear(impl);
    if (cached.first && cached.first->length() >= worthKeeping && !cached.first->hasOneRef())
        rt().displacedStrings[0].add(cached.first, cached.second);
    cached = { &impl, expansion };
}
void Str::initializeWide(StringImpl& impl)
{
    m_data = impl.span16().data();
    m_width = 2;
    if (m_string->inlineTypeFlags() & hasNoSurrogatesFlag)
        return;
    auto& cached = expansionNear(impl);
    if (cached.first != &impl) {
        Runtime::Expansion expansion;
        for (auto& displaced : rt().displacedStrings)
            expansion = !expansion.memory && m_size >= worthKeeping ? displaced.get(&impl) : expansion;
        if (!expansion.memory && !(expansion = { expand(impl) }).memory)
            return void(withoutSurrogates(m_string));
        remember(impl, expansion);
    }
    m_data = cached.second.characters.data();
    m_size = cached.second.characters.size();
    m_width = 4;
}

template<typename T> static JSString* copyAs(auto source)
{
    if (source.size() <= 1)
        return source.empty() ? emptyStr() : jsSingleCharacterString(vm(), source[0]);
    std::span<T> characters;
    JSString* result = TRY(newUninitializedStr(source.size(), characters));
    if constexpr (sizeof(source[0]) < 4)
        StringImpl::copyCharacters(characters, source);
    else
        std::ranges::copy(source, characters.begin());
    return result;
}

JSString* newStr(std::span<const Latin1Character> characters) { return copyAs<Latin1Character>(characters); }
JSString* newStr(std::span<const char16_t> characters) { return WTF::charactersAreAllLatin1(characters) ? copyAs<Latin1Character>(characters) : withoutSurrogates(copyAs<char16_t>(characters)); }
JSString* newStr(std::string_view text) { return decodeUTF8(bytesOf(text), "replace"); }
JSString* characterStr(char32_t c) { return c <= 0xffff ? jsSingleCharacterString(vm(), static_cast<char16_t>(c)) : copyAs<char16_t>(std::span<const char16_t>(std::array<char16_t, 2> { U16_LEAD(c), U16_TRAIL(c) })); }

// Unless there are lone surrogates.
static std::optional<size_t> unitCount(std::span<const char32_t> characters)
{
    unsigned count = characters.size(), surrogates = 0;
    for (char32_t c : characters)
        count += c > 0xffff, surrogates |= U_IS_SURROGATE(c);
    return surrogates || characters.size() > String::MaxLength ? std::nullopt : std::optional(count);
}
static void encode(std::span<const char32_t> characters, char16_t* units)
{
    for (size_t i = 0; char32_t c : characters)
        U16_APPEND_UNSAFE(units, i, c);
}
JSString* newStr(std::span<const char32_t> characters)
{
    auto count = unitCount(characters);
    if (count == characters.size())
        return std::accumulate(characters.begin(), characters.end(), 0U, std::bit_or()) < 0x100 ? copyAs<Latin1Character>(characters) : withoutSurrogates(copyAs<char16_t>(characters));
    if (std::span<char16_t> units; count) {
        JSString* result = TRY(newUninitializedStr(*count, units));
        return encode(characters, units.data()), result;
    }
    StrBuilder builder;
    builder.append(characters);
    return builder.finish();
}

constexpr unsigned bitsOfAddress = 45, hiddenBitsOfHash = 24 - (64 - bitsOfAddress);
constexpr uint64_t removedString = 1;
static JSString* stringIn(uint64_t slot) { return std::bit_cast<JSString*>(slot << (64 - bitsOfAddress) >> (61 - bitsOfAddress)); }
static ALWAYS_INLINE uint64_t& slotOf(uint64_t hash, const auto& matches)
{
    auto slots = rt().internedStrings.slots.mutableSpan();
    for (size_t i = hash * slots.size() >> 24;; ++i) {
        if (uint64_t& slot = slots.data()[i & (slots.size() - 1)]; !slot || (slot >> bitsOfAddress == hash >> hiddenBitsOfHash && slot != removedString && matches(stringIn(slot))))
            return slot;
    }
}
static JSString* putInterned(uint64_t& slot, JSString* string)
{
    auto& [slots, young, fill] = rt().internedStrings;
    slot = uint64_t { string->getValueImpl()->existingHash() >> hiddenBitsOfHash } << bitsOfAddress | std::bit_cast<uint64_t>(string) >> 3;
    string->markAsAtom(), lifeOf(string) |= isInternedFlag, young.append(string);
    if (++fill * 2 > slots.size()) [[unlikely]] {
        fill -= std::ranges::count(slots, removedString);
        for (uint64_t old : std::exchange(slots, Vector<uint64_t>(FillWith { }, std::bit_ceil(fill * 3 + 4096), 0))) {
            if (old > removedString)
                slotOf(slots.size() >> (65 - bitsOfAddress) ? stringIn(old)->getValueImpl()->existingHash() : old >> bitsOfAddress << hiddenBitsOfHash, [](JSString*) { return false; }) = old;
        }
    }
    return string;
}
void forgetDeadInternedStrings()
{
    auto& [slots, young, fill] = rt().internedStrings;
    for (uint64_t& slot : slots.mutableSpan().first(vm().heap.collectionScope() == CollectionScope::Full ? slots.size() : 0))
        slot = slot <= removedString || vm().heap.isMarked(stringIn(slot)) ? slot : removedString;
    for (JSString* string : young) {
        if (uint64_t* slot = vm().heap.isMarked(string) ? nullptr : &slotOf(string->getValueImpl()->existingHash(), [&](JSString* other) { return other == string; }))
            *slot = !!*slot;
    }
    young.shrink(0);
}
JSString* internSlow(JSString* string)
{
    if (string->length() <= 1 && string->is8Bit())
        return newStr(view(string).span8());
    AtomStringImpl* atom = atomOf(string);
    uint64_t& slot = slotOf(atom->existingHash(), [&](JSString* other) { return other->getValueImpl() == atom; });
    return slot ? stringIn(slot) : putInterned(slot, string);
}
bool isInterned(JSString* string) { return (string->length() <= 1 && string->is8Bit()) || (lifeOf(string) & isInternedFlag); }
JSString* intern(std::span<const Latin1Character> text)
{
    if (text.size() <= 1)
        return newStr(text);
    WTF::HashTranslatorCharBuffer<Latin1Character> buffer { text };
    if (uint64_t slot = slotOf(buffer.hash, [&](JSString* other) { return WTF::equal(other->getValueImpl(), text); }))
        return stringIn(slot);
    JSString* result = jsNontrivialString(vm(), String(AtomStringImpl::add(buffer)));
    return putInterned(slotOf(buffer.hash, [](JSString*) { return false; }), result);
}
JSString* intern(AtomStringImpl* atom)
{
    uint64_t slot = slotOf(atom->existingHash(), [&](JSString* other) { return other->getValueImpl() == atom; });
    return slot ? stringIn(slot) : internSlow(jsString(vm(), String(atom)));
}
JSString* intern(StringView text) { return text.is8Bit() ? intern(text.span8()) : intern(text.toAtomString().impl()); }

JSString* Str::substring(ssize start, ssize end) const
{
    end = std::min(end, size());
    if (StringImpl& impl = *implOf(m_string); end - start >= lengthWorthSharing && end - start < size() && (end - start) * 2 >= impl.lengthOfBuffer()) [[unlikely]] {
        if (m_width < 4)
            return withoutSurrogates(jsNontrivialString(vm(), StringImpl::createSubstringSharingImpl(impl, start, end - start)));
        if (auto before = unitCount(span<char32_t>().first(start)), after = unitCount(span<char32_t>().subspan(end)); before && after && expansionNear(impl).first == &impl) {
            Ref result = StringImpl::createSubstringSharingImpl(impl, *before, impl.length() - *before - *after);
            remember(result, { span<char32_t>().subspan(start, end - start), expansionNear(impl).second.memory });
            return jsNontrivialString(vm(), WTF::move(result));
        }
    }
    return end - start == size() ? m_string : start >= end ? emptyStr() : visit([&](auto span) { return newStr(span.subspan(start, end - start)); });
}

ssize Str::find(char32_t c, ssize start) const
{
    return visit([&]<typename T>(std::span<const T> span) -> ssize {
        const T* found = static_cast<T>(c) == c && start < size() ? findCharacter<T>(span.data() + start, span.data() + size(), c) : nullptr;
        return found ? found - span.data() : -1;
    });
}

ssize Str::reverseFind(char32_t c) const { return visit([&](auto span) { return span.rend() - std::find(span.rbegin(), span.rend(), c) - 1; }); }
ssize Str::find(const Str& needle, ssize start, ssize end) const { return StringLib::find(*this, needle, start, end); }
char32_t Str::maxCharacter() const { return visit([](auto span) -> char32_t { return std::accumulate(span.begin(), span.end(), U'\0', [](char32_t a, char32_t b) { return std::max(a, b); }); }); }
JSValue Str::finish(StrBuilder& builder) { return builder.finish(); }

int compareStrings(JSString* a, JSString* b)
{
    if (StringImpl *x = implOf(a), *y = implOf(b); !x->is8Bit() && !y->is8Bit()) {
        if (auto [p, q] = std::ranges::mismatch(x->span16(), y->span16()); p != x->span16().end() && q != y->span16().end() && std::max(*p, *q) < 0xd800)
            return *p - *q;
    }
    return Str(a).visit([&](auto x) {
        return Str(b).visit([&](auto y) -> int {
            if constexpr (sizeof(x[0]) + sizeof(y[0]) == 2) {
                if (int result = memcmp(x.data(), y.data(), std::min(x.size(), y.size())))
                    return result;
            } else if (auto [p, q] = std::ranges::mismatch(x, y, std::equal_to<char32_t>()); p != x.end() && q != y.end())
                return static_cast<int>(*p) - static_cast<int>(*q);
            return (x.size() > y.size()) - (x.size() < y.size());
        });
    });
}

void StrBuilder::willAppendLowSurrogate()
{
    unsigned i = m_builder.hasOverflowed() || m_builder.is8Bit() ? 0 : m_builder.length();
    while (i && m_builder[i - 1] == surrogateSeparator)
        --i;
    if (i && U16_IS_LEAD(m_builder[i - 1]))
        m_builder.append(surrogateSeparator);
}

void StrBuilder::appendSlow(char32_t c)
{
    if (U16_IS_TRAIL(c))
        willAppendLowSurrogate();
    if (c > 0xffff)
        m_builder.append(static_cast<char16_t>(U16_LEAD(c)));
    m_builder.append(static_cast<char16_t>(c > 0xffff ? U16_TRAIL(c) : c));
}

void StrBuilder::append(std::span<const char32_t> characters)
{
    for (char32_t c : characters)
        append(c);
}

void StrBuilder::append(JSString* string)
{
    StringView text = view(string);
    m_last = text.isEmpty() ? m_last : string;
    if (!text.is8Bit() && startsWithLowSurrogate(text.span16()))
        willAppendLowSurrogate();
    m_builder.append(text);
}

void StrBuilder::appendRepeated(char32_t c, ssize count)
{
    if (count > 64 && !hasOverflowed())
        reserve(m_builder.length() + std::min<ssize>(count, String::MaxLength + 1LL));
    while (count-- > 0 && !hasOverflowed())
        append(c);
}

void StrBuilder::appendUTF8(std::string_view text) { charactersAreAllASCII(byteCast<Latin1Character>(std::span(text))) ? append(text) : append(newStr(text)); }
JSString* StrBuilder::finish() { return hasOverflowed() ? memoryError() : jsString(vm(), m_builder.toString()); }

bool StrBuilder::appendRepr(JSValue value)
{
    value.isInt32() ? appendNumber(value.asInt32()) : append(TRY(repr(value)));
    return true;
}

bool StrBuilder::appendStr(JSValue value)
{
    value.isInt32() ? appendNumber(value.asInt32()) : append(TRY(str(value)));
    return true;
}

JSString* concat(JSString* a, JSString* b)
{
    if (sumOverflows<int32_t>(a->length(), b->length()))
        return memoryError();
    if (a->is8Bit() || b->is8Bit() || !a->length() || (!a->isRope() && view(a).span16().back() < 0xd800) || view(b).is8Bit() || !startsWithLowSurrogate(view(b).span16())) [[likely]]
        return jsString(global(), a, b);
    return format("%U%U", a, b);
}

JSValue join(JSString* separator, Values items)
{
    if (items.size() == 1 && items[0].isString())
        return items[0];
    size_t length = items.empty() ? 0 : (items.size() - 1) * separator->length();
    bool is8Bit = separator->is8Bit();
    for (size_t i = 0; i < items.size(); ++i) {
        if (!isStr(items[i]))
            return typeError("sequence item %zd: expected str instance, %.80s found", i, items[i]);
        length += asStr(items[i])->length();
        is8Bit &= asStr(items[i])->is8Bit();
    }
    auto appendAll = [&](const auto& append) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (i && separator->length())
                append(separator);
            append(asStr(items[i]));
        }
    };
    if (is8Bit && length > 1) {
        std::span<Latin1Character> characters;
        JSString* result = TRY(newUninitializedStr(length, characters));
        appendAll([&](JSString* piece) { view(piece).getCharacters(consumeSpan(characters, piece->length())); });
        return result;
    }
    StrBuilder builder;
    builder.reserve(length);
    appendAll([&](JSString* piece) { builder.append(piece); });
    return builder.finish();
}

JSValue join(JSString* separator, JSValue iterable) { return join(separator, TRY(FastSequence::of(iterable, "can only join an iterable")).span()); }
JSString* expandTabs(JSString* string, int tabSize) { return Str(string).find('\t') < 0 ? string : asOrNull<JSString>(StringLib::expandTabs(Str(string), tabSize)); }
JSString* replace(JSString* string, JSString* old, JSString* replacement, ssize count) { return asOrNull<JSString>(StringLib::replace(Str(string), Str(old), Str(replacement), count)); }
PyList* split(JSString* string, JSString* separator, ssize max) { return separator ? StringLib::split(Str(string), Str(separator), max, Forward) : splitWhitespace(Str(string), max, Forward); }
bool isIdentifier(JSString* string) { return all(Str(string), Unicode::isXIDContinue).isTrue() && (Str(string)[0] == '_' || Unicode::isXIDStart(Str(string)[0])); }

void StrBuilder::appendEscape(char32_t c) { appendFormat(c < 0x100 ? "\\x%02x" : c < 0x10000 ? "\\u%04x" : "\\U%08x", c); }

static JSString* quoted(const char* prefix, auto characters, const auto& isPrintable)
{
    char32_t quote = std::count(characters.begin(), characters.end(), '\'') && !std::count(characters.begin(), characters.end(), '"') ? '"' : '\'';
    StrBuilder builder;
    builder.reserve(characters.size() + 3);
    builder.append(prefix);
    builder.append(quote);
    for (char32_t c : characters) {
        if (c == quote || c == '\\')
            builder.append('\\');
        if ((c >= ' ' && c < 0x7f) || (c > 0x7f && isPrintable(c)))
            builder.append(c);
        else if (c == '\t' || c == '\n' || c == '\r')
            builder.append(c == '\t' ? "\\t" : c == '\n' ? "\\n" : "\\r");
        else
            builder.appendEscape(c);
    }
    builder.append(quote);
    return builder.finish();
}
JSString* strRepr(JSString* string) { return Str(string).visit([](auto span) { return quoted("", span, Unicode::isPrintable); }); }
JSString* bytesRepr(Bytes bytes) { return quoted("b", bytes, [](char32_t) { return false; }); }

JSString* digitsAndSpacesToASCII(JSString* string)
{
    if (isASCII(string) && view(string).is8Bit())
        return string;
    StrBuilder builder;
    for (char32_t c : Str(string)) {
        if (c >= 127 && !Unicode::isSpace(c) && Unicode::decimalValue(c) < 0)
            return builder.append('?'), builder.finish();
        builder.append(static_cast<char>(c < 127 ? c : Unicode::isSpace(c) ? ' ' : '0' + Unicode::decimalValue(c)));
    }
    return builder.finish();
}

enum class Case { Same, Lower, Upper, Title, Folded };
static JSValue changeCase(const Str& self, const auto& caseAt)
{
    auto isCasedFrom = [&](ssize i, int step) {
        while (isValidIndex(i += step, self.size()) && Unicode::isCaseIgnorable(self[i])) { }
        return isValidIndex(i, self.size()) && Unicode::isCased(self[i]);
    };
    StrBuilder builder;
    builder.reserve(self.size());
    for (ssize i = 0; i < self.size(); ++i) {
        char32_t c = self[i];
        Case wanted = caseAt(i);
        if (wanted == Case::Same || (wanted == Case::Lower && c == 0x3a3))
            builder.append(wanted == Case::Same ? c : isCasedFrom(i, -1) && !isCasedFrom(i, 1) ? U'ς' : U'σ');
        else if (wanted == Case::Folded)
            Unicode::appendFolded(builder, c);
        else
            Unicode::appendMapping(builder, c, wanted == Case::Lower ? Unicode::recordOf(c).lower : wanted == Case::Upper ? Unicode::recordOf(c).upper : Unicode::recordOf(c).title);
    }
    return builder.finish();
}

static JSValue changeAllTo(const Str& self, Case wanted)
{
    if (!isASCII(self.string()))
        return changeCase(self, [&](ssize) { return wanted; });
    return newStr(String(wanted == Case::Upper ? implOf(self)->convertToASCIIUppercase() : implOf(self)->convertToASCIILowercase()));
}

struct FillCharacter {
    FillCharacter(const char*) { }
    char32_t value { ' ' };
};
static bool convert(JSValue value, FillCharacter& result, Parameter)
{
    if (!isStr(value))
        return typeError("The fill character must be a unicode character, not %.100s", value);
    if (Str(value).size() != 1)
        return typeError("The fill character must be exactly one character long");
    result.value = Str(value)[0];
    return true;
}

static JSValue foundOrRaise(ssize index) { return index >= 0 ? pyInt(index) : valueError("substring not found"); }

static JSValue strip(const Str& self, JSValue characters, Sides sides, const char* name)
{
    if (isNone(characters))
        return strip(self, sides, Unicode::isSpace);
    return isStr(characters) ? strip(self, sides, [set = Str(characters)](char32_t c) { return set.find(c) >= 0; }) : typeError("%s arg must be None or str", name);
}

static JSValue splitAt(JSValue whole, JSValue separator, ssize max, Direction direction)
{
    Str self(whole);
    auto kindOf = [](const Str& text) { return (text.maxCharacter() > 0xff) + (text.maxCharacter() > 0xffff); };
    if (whole.isObject() && isStr(separator) && (self.size() < Str(separator).size() || kindOf(self) < kindOf(Str(separator))))
        return listOf(whole);
    return isNone(separator) ? splitWhitespace(self, max, direction) : isStr(separator) ? split(self, Str(separator), max, direction) : typeError("must be str or None, not %.100s", separator);
}

static JSValue partitionAt(JSValue self, JSValue separator, Direction direction) { return isStr(separator) ? partition(Str(self), self, Str(separator), separator, direction) : typeError("must be str, not %T", separator); }

static JSValue hasAffix(const Str& self, JSValue affix, ssize start, ssize end, Direction direction, const char* name)
{
    if (!isTuple(affix))
        return isStr(affix) ? pyBool(matchesAtEdge(self, Str(affix), start, end, direction)) : typeError("%s first arg must be str or a tuple of str, not %.100s", name, affix);
    for (JSValue item : *asTuple(affix)) {
        if (!isStr(item))
            return typeError("tuple for %s must only contain str, not %.100s", name, item);
        if (matchesAtEdge(self, Str(item), start, end, direction))
            return True;
    }
    return False;
}

static bool isCapital(char32_t c) { return Unicode::isUpper(c) || Unicode::isTitle(c); }

PY_TYPE(str_iterator, "str_iterator", PyIndexIterator, object)
PY_TYPE(str_ascii_iterator, "str_ascii_iterator", PyIndexIterator, object)
PY_TYPE(str, "str", PyBox, object)
ONLY_WRITES(str, Nothing, ALL)
NEW(str, "(object=<unrepresentable>, encoding=<unrepresentable>, errors=<unrepresentable>)")(PyType* type, JSValue object, CString encoding, CString errors)
{
    JSValue result = TRY(!object ? emptyStr() : encoding || errors ? decodeObject(object, encoding, errors) : strObject(object));
    return type == ty().str ? result : boxUnless(false, type, asStr(result));
}
SLOT(str, tp_vectorcall)(PyType* type, const Args& args)
{
    if (args.size() == 1 && !args.keywords)
        return strObject(args[0]);
    TRY(args.keywords || checkPositional("str", args.size(), 0, 3));
    for (ssize i = 1; i < args.size() && !args.keywords; ++i) {
        if (!isStr(args[i]))
            return typeError("str() argument '%s' must be str, not %T", i == 1 ? "encoding" : "errors", args[i]);
        TRY(args.size() < 3 || isStr(args[2]) || utf8WithoutNulls(args[1]));
    }
    return type->tp_new(type, args);
}
SLOT(str, tp_repr)(JSValue self) { return strRepr(asStr(self)); }
SLOT(str, tp_str)(JSValue self) { return asStr(self); }
SLOT(str, tp_hash)(JSValue self) { return hashStr(asStr(self)); }
SLOT(str, tp_richcompare)(JSValue self, JSValue other, CompareOp op)
{
    if (!isStr(other))
        return NotImplemented;
    return pyBool(op == EQ || op == NE ? equalStrings(asStr(self), asStr(other)) == (op == EQ) : compareWith(op, compareStrings(asStr(self), asStr(other)), 0));
}
SLOT(str, tp_iter)(JSValue self) { return PyIndexIterator::create(self.isString() && isASCII(asStr(self)) ? TYPE(str_ascii_iterator) : TYPE(str_iterator), self); }
SLOT(str, nb_remainder)(JSValue self, JSValue arguments)
{
    JSValue result = TRY(isStr(self) ? percentFormat(asStr(self), arguments) : NotImplemented);
    return self.isObject() && isStr(self) && asStr(self)->length() && Str(self).find('%') < 0 ? self : result;
}
SLOT(str, sq_length)(JSValue self) { return strLength(asStr(self)); }
USE_SLOT(str, mp_length, str_sq_length)
SLOT(str, sq_concat)(JSValue self, JSValue other) { return isStr(other) ? concat(asStr(self), asStr(other)) : typeError("can only concatenate str (not \"%.200s\") to str", other); }
SLOT(str, sq_item)(JSValue self, ssize i) { return isValidIndex(i, Str(self).size()) ? characterStr(Str(self)[i]) : indexError("string index out of range"); }
SLOT(str, sq_contains)(JSValue self, JSValue part) { return isStr(part) ? Truth(find(Str(self), Str(part), 0, ssizeMax) >= 0) : typeError("'in <string>' requires string as left operand, not %.100s", part); }
SLOT(str, sq_repeat)(JSValue self, ssize count)
{
    Str text(self);
    if (count <= 1 || !text.size())
        return count == 1 ? text.string() : emptyStr();
    if (text.size() > ssizeMax / count)
        return overflowError("repeated string is too long");
    return text.visit([&]<typename T>(std::span<const T> unit) -> JSValue {
        if constexpr (sizeof(T) == 4) {
            StrBuilder builder;
            for (builder.reserve(text.size() * count); count-- && !builder.hasOverflowed();)
                builder.append(text.string());
            return builder.finish();
        } else {
            std::span<T> characters;
            JSString* result = TRY(newUninitializedStr(unit.size() * count, characters));
            std::ranges::copy(unit, characters.begin());
            repeatInPlace(characters.data(), unit.size(), characters.size());
            return result;
        }
    });
}
SLOT(str, mp_subscript)(JSValue self, JSValue key)
{
    if (!hasIndex(key))
        return isSlice(key) ? slice(Str(self), TRY(as<PySlice>(key)->unpack())) : typeError("string indices must be integers, not '%.200s'", key);
    ssize i = TRY(toSize(key, ty().IndexError));
    return str_sq_item(self, i < 0 ? i + strLength(asStr(self)) : i);
}
DEF(str, __format__)(JSValue self, Str spec) { return originalIfSame(spec.size() ? formatWith(formatStr, self, spec) : asStr(self = TRY(strObject(self))), self); }
DEF(str, __getnewargs__)(JSString* self) { return tupleOf(newStr(String(implOf(self)))); }
DEF(str, __sizeof__)(JSValue self)
{
    char32_t max = Str(self).maxCharacter();
    return pyInt((!self.isString() ? 64 : max < 0x80 ? 40 : 56) + (Str(self).size() + 1) * (max < 0x100 ? 1 : max < 0x10000 ? 2 : 4));
}
DEF(str, format)(JSValue self, const Args& args) { return formatMethod(self, &args, args.keywords ? TRY(args.keywordsAsDict()) : nullptr); }
DEF(str, format_map)(JSValue self, JSValue mapping) { return formatMethod(self, nullptr, mapping); }
DEF(str, encode)(JSValue self, CString encoding /* = { } */, CString errors /* = { } */) { return encode(self, encoding, errors); }
DEF(str, lower)(Str self) { return changeAllTo(self, Case::Lower); }
DEF(str, upper)(Str self) { return changeAllTo(self, Case::Upper); }
DEF(str, casefold)(Str self) { return changeAllTo(self, Case::Folded); }
DEF(str, capitalize)(Str self) { return changeCase(self, [](ssize i) { return i ? Case::Lower : Case::Title; }); }
DEF(str, title)(Str self) { return changeCase(self, [&](ssize i) { return i && Unicode::isCased(self[i - 1]) ? Case::Lower : Case::Title; }); }
DEF(str, swapcase)(Str self) { return changeCase(self, [&](ssize i) { return Unicode::isUpper(self[i]) ? Case::Lower : Unicode::isLower(self[i]) ? Case::Upper : Case::Same; }); }
DEF(str, center)(Str self, ssize width, FillCharacter fill) { return pad(self, width, Both, fill.value); }
DEF(str, ljust)(Str self, ssize width, FillCharacter fill) { return pad(self, width, Right, fill.value); }
DEF(str, rjust)(Str self, ssize width, FillCharacter fill) { return pad(self, width, Left, fill.value); }
DEF(str, zfill)(Str self, ssize width) { return zeroFill(self, width); }
DEF(str, expandtabs)(JSString* self, int tabSize) { return expandTabs(self, tabSize); }
DEF(str, count)(Str self, Str part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return pyInt(count(self, part, start, end)); }
DEF(str, find)(Str self, Str part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return pyInt(find(self, part, start, end)); }
DEF(str, rfind)(Str self, Str part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return pyInt(find(self, part, start, end, Backward)); }
DEF(str, index)(Str self, Str part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return foundOrRaise(find(self, part, start, end)); }
DEF(str, rindex)(Str self, Str part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return foundOrRaise(find(self, part, start, end, Backward)); }
DEF(str, startswith)(Str self, JSValue prefix, SliceIndex start, SliceIndex end /* = ssizeMax */) { return hasAffix(self, prefix, start, end, Forward, "startswith"); }
DEF(str, endswith)(Str self, JSValue suffix, SliceIndex start, SliceIndex end /* = ssizeMax */) { return hasAffix(self, suffix, start, end, Backward, "endswith"); }
DEF(str, removeprefix)(Str self, Str prefix) { return removeEdge(self, prefix, Forward); }
DEF(str, removesuffix)(Str self, Str suffix) { return removeEdge(self, suffix, Backward); }
DEF(str, replace)(Str self, Str old, Str replacement, ssize max) { return StringLib::replace(self, old, replacement, old.string() == replacement.string() ? 0 : max); }
DEF(str, join)(JSString* self, JSValue iterable) { return join(self, iterable); }
DEF(str, strip)(Str self, JSValue characters) { return strip(self, characters, Both, "strip"); }
DEF(str, lstrip)(Str self, JSValue characters) { return strip(self, characters, Left, "lstrip"); }
DEF(str, rstrip)(Str self, JSValue characters) { return strip(self, characters, Right, "rstrip"); }
DEF(str, split)(JSValue self, JSValue separator, ssize max) { return splitAt(self, separator, max, Forward); }
DEF(str, rsplit)(JSValue self, JSValue separator, ssize max) { return splitAt(self, separator, max, Backward); }
DEF(str, splitlines)(Str self, bool keepEnds) { return splitLines(self, keepEnds); }
DEF(str, partition)(JSValue self, JSValue separator) { return partitionAt(self, separator, Forward); }
DEF(str, rpartition)(JSValue self, JSValue separator) { return partitionAt(self, separator, Backward); }
DEF(str, isascii)(JSString* self) { return pyBool(isASCII(self)); }
DEF(str, islower)(Str self) { return hasOnlyCase(self, Unicode::isLower, isCapital); }
DEF(str, isupper)(Str self) { return hasOnlyCase(self, Unicode::isUpper, [](char32_t c) { return Unicode::isLower(c) || Unicode::isTitle(c); }); }
DEF(str, istitle)(Str self) { return isTitle(self, isCapital, Unicode::isLower); }
DEF(str, isspace)(Str self) { return all(self, Unicode::isSpace); }
DEF(str, isalpha)(Str self) { return all(self, Unicode::isAlpha); }
DEF(str, isalnum)(Str self) { return all(self, Unicode::isAlphanumeric); }
DEF(str, isdecimal)(Str self) { return all(self, [](char32_t c) { return Unicode::decimalValue(c) >= 0; }); }
DEF(str, isdigit)(Str self) { return all(self, [](char32_t c) { return Unicode::digitValue(c) >= 0; }); }
DEF(str, isnumeric)(Str self) { return all(self, Unicode::isNumeric); }
DEF(str, isprintable)(Str self) { return self.size() ? all(self, Unicode::isPrintable) : True; }
DEF(str, isidentifier)(JSString* self) { return pyBool(isIdentifier(self)); }
STATICMETHOD(str, maketrans)(JSValue x, Str y, Str z)
{
    PyDict* result = newDict();
    if (!y) {
        if (!isExactAnyDict(x))
            return typeError("if you give only one argument to maketrans it must be a dict");
        for (auto [key, value] : *asDict(x)) {
            if (isStr(key) ? Str(key).size() != 1 : !isInt(key))
                return isStr(key) ? valueError("string keys in translatetable must be of length 1") : typeError("keys in translate table mustbe strings or integers");
            TRY(result->set(isStr(key) ? pyInt(Str(key)[0]) : key, value));
        }
        return result;
    }
    if (!isStr(x))
        return typeError("first maketrans argument must be a string if there is a second argument");
    Str from(x);
    if (from.size() != y.size())
        return valueError("the first two maketrans arguments must have equal length");
    for (ssize i = 0; i < y.size(); ++i)
        TRY(result->set(pyInt(from[i]), pyInt(y[i])));
    for (char32_t c : z)
        TRY(result->set(pyInt(c), None));
    return result;
}
JSString* translateCharmap(JSString* self, JSValue table, const char* errors)
{
    StrBuilder builder;
    enum : uint8_t { IsDeleted = 0xfe, IsUnknown };
    std::array<uint8_t, 128> known;
    known.fill(IsUnknown);
    bool remembers = isASCII(self); // As long as the result is.
    auto lookUp = [&](char32_t c) -> Maybe {
        JSValue value = getOptionalItem(table, pyInt(c)).value_or(JSValue());
        TRY(!hasError() || swallow(ty().LookupError));
        if (value && isInt(value) && !isValidIndex(clampToInt64(value), maxCodePoint + 1))
            return valueError("character mapping must be in range(0x110000)");
        return !value || isInt(value) || isStr(value) || isNone(value) ? Maybe(value) : typeError("character mapping must return integer, None or str");
    };
    bool ignores = errors && !strcmp(errors, "ignore");
    PoolMark mark;
    for (ssize i = 0; i < strLength(self); mark.finish()) {
        char32_t c = Str(self)[i++];
        if (remembers && known[c] != IsUnknown) {
            known[c] == IsDeleted ? void() : void(builder.append(char32_t { known[c] }));
            continue;
        }
        JSValue value = TRY(lookUp(c));
        if (uint64_t code = !value ? c : isInt(value) ? clampToInt64(value) : isStr(value) && strLength(asStr(value)) == 1 ? Str(value)[0] : 128; remembers) {
            (remembers = code < 128 || (isNone(value) && ignores)) ? known[c] = code < 128 ? code : IsDeleted : 0;
            --i;
        } else if (!value || isInt(value))
            builder.append(static_cast<char32_t>(code));
        else if (isStr(value))
            builder.append(asStr(value));
        else {
            ssize start = i - 1;
            while (i < strLength(self) && TRY(TIDY(lookUp(Str(self)[i]))) == None)
                ++i;
            TRY_OR(continue, !ignores);
            JSValue pair = TRY(call(TRY(lookupErrorHandler(errors)), TRY(call(ty().UnicodeTranslateError, self, pyInt(start), pyInt(i), STR("character maps to <undefined>")))));
            TRY((isTuple(pair) && asTuple(pair)->size() == 2 && isStr(asTuple(pair)->at(0))) || typeError("translating error handler must return (str, int) tuple"));
            builder.append(asStr(asTuple(pair)->at(0)));
            i = std::max<ssize>(TRY(toSize(asTuple(pair)->at(1), nullptr)), 0);
        }
    }
    return builder.finish();
}
DEF(str, translate)(JSString* self, JSValue table) { return translateCharmap(self, table, "ignore"); }

SLOT(str_iterator, tp_iternext)(PyIndexIterator* self)
{
    Str text(TRY(self->sequence.get()));
    return self->index < text.size() ? characterStr(text[self->index++]) : self->finish();
}
DEF(str_iterator, __length_hint__)(PyIndexIterator* self) { return pyInt(self->sequence ? strLength(asStr(self->sequence)) - self->index : 0); }
DEF(str_iterator, __reduce__)(PyIndexIterator* self) { return self->reduce(ID(iter), emptyStr()); }
DEF(str_iterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, 0, [&] { return strLength(asStr(self->sequence)); }); }
SHARE(str_ascii_iterator, str_iterator, tp_iternext, __length_hint__, __reduce__, __setstate__)

#include "PyStr.inc"

} // namespace JSC::Py
