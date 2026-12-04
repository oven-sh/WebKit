#include "config.h"
#include "Py.h"

namespace JSC::Py {

namespace {
using Py_UCS2 = char16_t;
using Py_UCS4 = char32_t;
struct _PyUnicode_DatabaseRecord {
    uint8_t category, combining, bidirectional, mirrored, eastAsianWidth, quickCheck, graphemeBreak, conjunctBreak, isPictographic;
};
struct change_record {
    uint8_t bidirectional, category, decimal, mirrored, eastAsianWidth;
    double numeric;
};
#include "unicode/unicodedata_db.h"
#include "unicode/unicodename_db.h"
}

template<int shift> static unsigned lookUp(const auto* first, const auto* second, unsigned key) { return second[(first[key >> shift] << shift) + (key & ((1 << shift) - 1))]; }
static auto& recordOf(char32_t c) { return _PyUnicode_Database_Records[lookUp<SHIFT>(index1, index2, c)]; }
static bool isOld(JSObject* database) { return database && !isModule(database); }
static const change_record& changesOf(JSObject* database, char32_t c) { return *get_change_3_2_0(isOld(database) ? c : 0); }
static bool isUnassigned(JSObject* database, char32_t c) { return !changesOf(database, c).category; }
#define PROPERTY(name) (isUnassigned(self, c) ? 0 : changesOf(self, c).name != 0xff ? changesOf(self, c).name : recordOf(c).name)

constexpr char32_t SBase = 0xac00, LBase = 0x1100, VBase = 0x1161, TBase = 0x11a7;
constexpr unsigned LCount = 19, VCount = 21, TCount = 28;
static std::u32string decompositionOf(JSObject* database, char32_t c, unsigned& prefix)
{
    if (unsigned index = c - SBase; index < LCount * VCount * TCount)
        return std::u32string { LBase + index / (VCount * TCount), VBase + index / TCount % VCount }.append(!!(index % TCount), TBase + index % TCount);
    const unsigned* data = decomp_data + (isUnassigned(database, c) ? 0 : lookUp<DECOMP_SHIFT>(decomp_index1, decomp_index2, c));
    prefix = *data & 255;
    return { data + 1, data + 1 + (*data >> 8) };
}

static void decompose(JSObject* database, char32_t c, bool isCompatibility, std::u32string& result)
{
    unsigned prefix = 0;
    char32_t correction = isOld(database) ? normalization_3_2_0(c) : 0;
    std::u32string parts = correction ? std::u32string(1, correction) : decompositionOf(database, c, prefix);
    if (parts.empty() || (prefix && !isCompatibility))
        return result.push_back(c);
    for (char32_t part : parts)
        decompose(database, part, isCompatibility, result);
}

static char32_t compose(char32_t first, char32_t second)
{
    if (first - LBase < LCount && second - VBase < VCount)
        return SBase + ((first - LBase) * VCount + second - VBase) * TCount;
    if (first - SBase < LCount * VCount * TCount && !((first - SBase) % TCount) && second - TBase - 1 < TCount - 1)
        return first + second - TBase;
    auto find = [](const reindex* range, int c) {
        while (range->start && c > range->start + range->count)
            ++range;
        return range->start && c >= range->start ? range->index + c - range->start : -1;
    };
    int last = find(nfc_last, second);
    int start = last < 0 ? -1 : find(nfc_first, first);
    return start < 0 ? 0 : lookUp<COMP_SHIFT>(comp_index, comp_data, start * TOTAL_LAST + last);
}

struct NormalForm {
    static std::optional<NormalForm> named(JSString* name)
    {
        for (int i = 0; const char* candidate : { "NFD", "NFKD", "NFC", "NFKC" }) {
            if (equalStrings(name, candidate))
                return NormalForm { i >= 2, !!(i & 1) };
            ++i;
        }
        return valueError("invalid normalization form");
    }
    bool certainlyHolds(JSObject* database, const Str& text)
    {
        TRY(!isOld(database));
        for (uint8_t previous = 0; char32_t c : text) {
            auto& record = recordOf(c);
            TRY((!record.combining || previous <= record.combining) && !(record.quickCheck >> (isComposed * 4 + isCompatibility * 2) & 3));
            previous = record.combining;
        }
        return true;
    }
    JSString* apply(JSObject* database, const Str& text)
    {
        if (certainlyHolds(database, text))
            return text;
        std::u32string result;
        for (char32_t c : text)
            decompose(database, c, isCompatibility, result);
        auto combining = [](char32_t c) { return recordOf(c).combining; };
        for (auto start = result.begin(); (start = std::find_if(start, result.end(), combining)) != result.end();)
            start = std::ranges::stable_sort(start, std::find_if_not(start, result.end(), combining), { }, combining);
        size_t size = isComposed ? 1 : result.size();
        for (size_t i = size, starter = 0; i < result.size(); ++i) {
            bool isBlocked = size - 1 != starter && combining(result[size - 1]) >= combining(result[i]);
            if (char32_t composed = isBlocked ? 0 : compose(result[starter], result[i])) {
                result[starter] = composed;
                continue;
            }
            starter = combining(result[i]) ? starter : size;
            result[size++] = result[i];
        }
        return newStr(std::span<const char32_t>(result).first(size));
    }
    bool isComposed;
    bool isCompatibility;
};
JSString* normalizeIdentifier(JSString* name)
{
    JSValue result = TRY(call(TRY(importAttr(ID(unicodedata), ID(normalize))), ID(NFKC), name));
    return isStr(result) ? asStr(result) : typeError("unicodedata.normalize() must return a string, not %.200s", typeOf(result)->shortName());
}

// Names

static constexpr std::string_view leadingJamo[] = { "G", "GG", "N", "D", "DD", "R", "M", "B", "BB", "S", "SS", "", "J", "JJ", "C", "K", "T", "P", "H" };
static constexpr std::string_view vowelJamo[] = { "A", "AE", "YA", "YAE", "EO", "E", "YEO", "YE", "O", "WA", "WAE", "OE", "YO", "U", "WEO", "WE", "WI", "YU", "EU", "YI", "I" };
static constexpr std::string_view trailingJamo[] = { "", "G", "GG", "GS", "N", "NJ", "NH", "D", "L", "LG", "LM", "LB", "LS", "LT", "LP", "LH", "M", "B", "BS", "S", "SS", "NG", "J", "C", "K", "T", "P", "H" };
static bool isAlias(char32_t c) { return c >= aliases_start && c < aliases_end; }
static bool isNamedSequence(char32_t c) { return c >= named_sequences_start && c < named_sequences_end; }
static int derivedPrefixOf(char32_t c)
{
    auto* range = std::ranges::find_if(derived_name_ranges, [&](auto& range) { return c >= range.first && c <= range.last; });
    return range == std::end(derived_name_ranges) ? -1 : range->prefixid;
}

// A node of the word graph of the names, which it numbers in alphabetical order.
struct NameNode {
    NameNode(unsigned offset) : cursor(offset), header(readNumber()), target(cursor) { }
    unsigned readNumber()
    {
        unsigned result = 0;
        for (unsigned shift = 0, byte = 0x80; byte & 0x80; shift += 7)
            result |= ((byte = packed_name_dawg[cursor++]) & 0x7f) << shift;
        return result;
    }
    bool isFinal() const { return header & 1; }
    unsigned nameCount() const { return header >> 1; }
    bool nextEdge()
    {
        TRY(!isAtLastEdge);
        unsigned number = readNumber();
        TRY(number || !label.empty());
        isAtLastEdge = number & 1;
        target += number >> 2;
        unsigned size = number & 2 ? 1 : packed_name_dawg[cursor++];
        label = textOf({ packed_name_dawg + std::exchange(cursor, cursor + size), size });
        return true;
    }
    unsigned cursor;
    unsigned header;
    unsigned target;
    std::string_view label;
    bool isAtLastEdge { false };
};

std::string Unicode::nameOf(char32_t c)
{
    if (int prefix = derivedPrefixOf(c); prefix >= 0) {
        std::string name = derived_name_prefixes[prefix];
        return prefix ? name.append(asciiView(format("%04X", c))) : name.append(leadingJamo[(c - SBase) / (VCount * TCount)]).append(vowelJamo[(c - SBase) / TCount % VCount]).append(trailingJamo[(c - SBase) % TCount]);
    }
    unsigned position = lookUp<DAWG_CODEPOINT_TO_POS_SHIFT>(dawg_codepoint_to_pos_index1, dawg_codepoint_to_pos_index2, c);
    TRY(position != DAWG_CODEPOINT_TO_POS_NOTFOUND);
    std::string name;
    for (NameNode node(0); !node.isFinal() || position--; node = node.target) {
        while (node.nextEdge() && position >= NameNode(node.target).nameCount())
            position -= NameNode(node.target).nameCount();
        name += node.label;
    }
    return name;
}

static std::optional<char32_t> codeNamed(std::string_view givenName)
{
    std::string upper(givenName);
    std::ranges::transform(upper, upper.begin(), toASCIIUpper<char>);
    std::string_view name = upper;
    if (auto* prefix = std::ranges::find_if(derived_name_prefixes, [&](const char* prefix) { return name.starts_with(prefix); }); prefix != std::end(derived_name_prefixes)) {
        name.remove_prefix(strlen(*prefix));
        unsigned code = 0;
        if (prefix != derived_name_prefixes) {
            TRY(name.size() >= 4 && name.size() <= 6 && name[0] != '0' && std::from_chars(name.begin(), name.end(), code, 16).ptr == name.end() && derivedPrefixOf(code) == prefix - derived_name_prefixes);
            return code;
        }
        for (auto column : { std::span<const std::string_view>(leadingJamo), { vowelJamo }, { trailingJamo } }) {
            auto longest = std::ranges::max_element(column, { }, [&](auto jamo) { return name.starts_with(jamo) ? jamo.size() + 1 : 0; });
            TRY(name.starts_with(*longest));
            name.remove_prefix(longest->size());
            code = code * column.size() + (longest - column.begin());
        }
        TRY(name.empty());
        return SBase + code;
    }
    unsigned position = 0;
    NameNode node(0);
    for (; !name.empty(); node = node.target) {
        position += node.isFinal();
        while (TRY(node.nextEdge()) && !name.starts_with(node.label))
            position += NameNode(node.target).nameCount();
        name.remove_prefix(node.label.size());
    }
    TRY(node.isFinal());
    return dawg_pos_to_codepoint[position];
}

std::optional<char32_t> Unicode::characterNamed(std::string_view name)
{
    char32_t c = TRY(codeNamed(name));
    TRY(!isNamedSequence(c));
    return isAlias(c) ? name_aliases[c - aliases_start] : c;
}

PY_TYPE(UCD, "unicodedata.UCD", PyObject, object)
GETTER(UCD, unidata_version)(JSValue) { return STR("3.2.0"); }
DEF(UCD, decimal)(JSObject* self, char32_t c, JSValue fallback)
{
    int value = isUnassigned(self, c) ? -1 : changesOf(self, c).decimal != 0xff ? changesOf(self, c).decimal : Unicode::decimalValue(c);
    return value >= 0 ? pyInt(value) : fallback ?: valueError("not a decimal");
}
DEF(UCD, digit)(JSObject*, char32_t c, JSValue fallback) { return Unicode::digitValue(c) >= 0 ? pyInt(Unicode::digitValue(c)) : fallback ?: valueError("not a digit"); }
DEF(UCD, numeric)(JSObject* self, char32_t c, JSValue fallback)
{
    double value = isUnassigned(self, c) ? -1 : changesOf(self, c).numeric ?: Unicode::numericValue(c);
    return value != -1 ? pyFloat(value) : fallback ?: valueError("not a numeric character");
}
DEF(UCD, category)(JSObject* self, char32_t c) { return intern(_PyUnicode_CategoryNames[PROPERTY(category)]); }
DEF(UCD, bidirectional)(JSObject* self, char32_t c) { return intern(_PyUnicode_BidirectionalNames[PROPERTY(bidirectional)]); }
DEF(UCD, combining)(JSObject* self, char32_t c) { return pyInt(isUnassigned(self, c) ? 0 : recordOf(c).combining); }
DEF(UCD, mirrored)(JSObject* self, char32_t c) { return pyInt(PROPERTY(mirrored)); }
DEF(UCD, east_asian_width)(JSObject* self, char32_t c) { return intern(_PyUnicode_EastAsianWidthNames[PROPERTY(eastAsianWidth)]); }
DEF(UCD, decomposition)(JSObject* self, char32_t c)
{
    unsigned prefix = 0;
    StrBuilder builder;
    for (char32_t part : decompositionOf(self, c, prefix))
        builder.appendFormat("%s%s%04X", builder.isEmpty() ? decomp_prefix[prefix] : "", prefix || !builder.isEmpty() ? " " : "", part);
    return builder.finish();
}
DEF(UCD, name)(JSObject* self, char32_t c, JSValue fallback)
{
    std::string name = isAlias(c) || isNamedSequence(c) || isUnassigned(self, c) ? "" : Unicode::nameOf(c);
    return !name.empty() ? newStr(name) : fallback ?: valueError("no such name");
}
DEF(UCD, lookup)(JSObject* self, ReadOnlyText& name)
{
    TRY(name.length <= NAME_MAXLEN || raise(ty().KeyError, "name too long"));
    auto c = codeNamed(textOf(name.span()));
    if (!c || (isOld(self) && (isAlias(*c) || isNamedSequence(*c))))
        return raise(ty().KeyError, "undefined character name '%s'", CString(textOf(name.span())));
    if (isNamedSequence(*c))
        return newStr(std::span(named_sequences[*c - named_sequences_start].seq).first(named_sequences[*c - named_sequences_start].seqlen));
    return characterStr(isAlias(*c) ? name_aliases[*c - aliases_start] : *c);
}
DEF(UCD, normalize)(JSObject* self, JSString* form, JSString* text) { return text->length() ? TRY(NormalForm::named(form)).apply(self, text) : text; }
DEF(UCD, is_normalized)(JSObject* self, JSString* form, JSString* text) { return pyBool(equalStrings(asStr(TRY(UCD_normalize(self, form, text))), text)); }

struct PySegment : PyObject {
    PY_CELL(PySegment, PyObject)
    PY_FIELDS(JSValue, text)
    static PySegment* create(PyType* type, JSValue text, ssize start, ssize end)
    {
        auto* segment = make<PySegment>(type);
        segment->text = text;
        segment->start = start;
        segment->end = end;
        return segment;
    }
    ssize start;
    ssize end;
};
PY_TYPE(Segment, "unicodedata.Segment", PySegment, object)
SLOT(Segment, tp_str)(PySegment* self) { return Str(asStr(self->text)).substring(self->start, self->end); }
SLOT(Segment, tp_repr)(PySegment* self) { return format("<Segment %zd:%zd>", self->start, self->end); }
MEMBER(Segment, start, start)
MEMBER(Segment, end, end)

PY_TYPE(GraphemeBreakIterator, "unicodedata.GraphemeBreakIterator", PySegment, object)
SLOT(GraphemeBreakIterator, tp_iternext)(PySegment* self)
{
    TRY(self->start < self->end);
    Str text(asStr(self->text));
    enum { Initial, Started, Joined } pictographic = Initial, conjunct = Initial;
    auto isAnyOf = [](int kind, auto... kinds) { return ((kind == kinds) || ...); };
    ssize end = self->start;
    for (int previous = GCB_Other, indicators = 0; end < self->end; ++end) {
        auto& record = recordOf(text[end]);
        int kind = record.graphemeBreak;
        bool continues = isAnyOf(previous, GCB_CR, GCB_LF, GCB_Control) || isAnyOf(kind, GCB_CR, GCB_LF, GCB_Control) ? previous == GCB_CR && kind == GCB_LF
            : (previous == GCB_L && isAnyOf(kind, GCB_L, GCB_V, GCB_LV, GCB_LVT)) || (isAnyOf(previous, GCB_LV, GCB_V) && isAnyOf(kind, GCB_V, GCB_T)) || (isAnyOf(previous, GCB_LVT, GCB_T) && kind == GCB_T)
                || isAnyOf(kind, GCB_Extend, GCB_ZWJ, GCB_SpacingMark) || previous == GCB_Prepend || (conjunct == Joined && record.conjunctBreak == InCB_Consonant) || (pictographic == Joined && record.isPictographic)
                || (kind == GCB_Regional_Indicator && indicators == 1);
        if (!continues && end != self->start)
            break;
        pictographic = record.isPictographic || (pictographic == Started && kind == GCB_Extend) ? Started : pictographic == Started && kind == GCB_ZWJ ? Joined : Initial;
        conjunct = record.conjunctBreak == InCB_Consonant ? Started : record.conjunctBreak == InCB_Extend ? conjunct : record.conjunctBreak == InCB_Linker && conjunct ? Joined : Initial;
        indicators = kind == GCB_Regional_Indicator ? indicators + 1 : 0;
        previous = kind;
    }
    return PySegment::create(TYPE(Segment), self->text, std::exchange(self->start, end), end);
}

PY_MODULE(unicodedata, "unicodedata")(PyModule* module)
{
    return module->add("unidata_version", UNIDATA_VERSION) && module->add(TYPE(UCD)) && module->add("ucd_3_2_0", TYPE(UCD)->allocate()) && module->add("_ucnhash_CAPI", newCapsule(module, "unicodedata._ucnhash_CAPI"));
}
SHARE(unicodedata, UCD, decimal, digit, numeric, category, bidirectional, combining, mirrored, east_asian_width, decomposition, name, lookup, is_normalized, normalize)
DEF(unicodedata, block)(char32_t c)
{
    auto* block = std::ranges::lower_bound(_PyUnicode_Blocks, c, { }, &_PyUnicode_Block::end);
    return intern(c >= block->start ? _PyUnicode_BlockNames[block->name] : "No_Block");
}
DEF(unicodedata, grapheme_cluster_break)(char32_t c) { return intern(_PyUnicode_GraphemeBreakNames[recordOf(c).graphemeBreak]); }
DEF(unicodedata, indic_conjunct_break)(char32_t c) { return intern(_PyUnicode_IndicConjunctBreakNames[recordOf(c).conjunctBreak]); }
DEF(unicodedata, extended_pictographic)(char32_t c) { return pyBool(!!recordOf(c).isPictographic); }
DEF(unicodedata, iter_graphemes)(StrObject text, ssize start, ssize end)
{
    adjustIndices(start, end, strLength(asStr(text)));
    return PySegment::create(TYPE(GraphemeBreakIterator), text, start, end);
}
DEF(unicodedata, isxidstart)(char32_t c) { return pyBool(Unicode::isXIDStart(c)); }
DEF(unicodedata, isxidcontinue)(char32_t c) { return pyBool(Unicode::isXIDContinue(c)); }

#include "PyUnicodeData.inc"

} // namespace JSC::Py
