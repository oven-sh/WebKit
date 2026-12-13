#include "config.h"
#include "Py.h"

#include <langinfo.h>
#include <locale.h>
#if OS(LINUX) && !OS(ANDROID)
#include <libintl.h>
#endif

namespace JSC::Py {

JSString* decodeLocale(std::string_view all, bool escapes)
{
    StrBuilder builder;
    mbstate_t state { };
    wchar_t c;
    for (auto text = all; !text.empty();) {
        size_t length = mbrtowc(&c, text.data(), text.size(), &state);
        bool isValid = length <= text.size() && c <= 0x10ffff && !U_IS_SURROGATE(c);
        if (!isValid && !escapes)
            return raiseObject(ty().UnicodeDecodeError, tupleOf(ID(locale), newBytes(all), pyInt(all.size() - text.size()), pyInt(all.size() - text.size() + 1), STR("decoding error")));
        builder.append(static_cast<char32_t>(isValid ? c : 0xdc00 + static_cast<uint8_t>(text[0])));
        text.remove_prefix(isValid && length ? length : 1);
        state = isValid ? state : mbstate_t { };
    }
    return builder.finish();
}

PyBytes* encodeLocale(JSValue string, bool escapes)
{
    Str text(string);
    TRY(text.find(0) < 0 || valueError("embedded null character"));
    std::string result;
    for (ssize i = 0; i < text.size(); ++i) {
        char buffer[MB_LEN_MAX] { static_cast<char>(text[i]) };
        int length = text[i] - 0xdc80 >= 0x80 ? wctomb(buffer, text[i]) : escapes ?: -1;
        if (length < 0)
            return raiseObject(ty().UnicodeEncodeError, tupleOf(ID(locale), string, pyInt(i), pyInt(i + 1), STR("encoding error")));
        result.append(buffer, length);
    }
    return newBytes(result);
}

static JSString* decodeStrictly(std::string_view text) { return decodeLocale(text, false); }
static JSString* decodeAs(int category, std::string text)
{
    if (std::ranges::all_of(text, isASCII<char>))
        return newStr(text);
    std::string previous = setlocale(LC_CTYPE, nullptr);
    setlocale(LC_CTYPE, setlocale(category, nullptr));
    JSString* result = decodeStrictly(text);
    setlocale(LC_CTYPE, previous.c_str());
    return result;
}
JSString* decodeLocaleNumeric(const char* text) { return decodeAs(LC_NUMERIC, text); }
JSString* localeEncoding() { return *nl_langinfo(CODESET) ? newStr(nl_langinfo(CODESET)) : STR("utf-8"); }

static std::optional<std::wstring> toWide(const Str& text)
{
    TRY(text.find(0) < 0 || valueError("embedded null character"));
    return text.visit([](auto characters) { return std::wstring(characters.begin(), characters.end()); });
}
static JSValue localeError() { return STATE(newExceptionType("locale.Error")); }
static PyList* groupingOf(const char* sizes)
{
    PyList* result = newList();
    for (bool more = *sizes; more; ++sizes)
        more = result->append(pyInt(*sizes)) && *sizes && *sizes != CHAR_MAX;
    return result;
}

PY_MACROS(addLanguageConstants, DAY_1, DAY_2, DAY_3, DAY_4, DAY_5, DAY_6, DAY_7, ABDAY_1, ABDAY_2, ABDAY_3, ABDAY_4, ABDAY_5, ABDAY_6, ABDAY_7, MON_1, MON_2, MON_3, MON_4, MON_5, MON_6, MON_7, MON_8, MON_9,
    MON_10, MON_11, MON_12, ABMON_1, ABMON_2, ABMON_3, ABMON_4, ABMON_5, ABMON_6, ABMON_7, ABMON_8, ABMON_9, ABMON_10, ABMON_11, ABMON_12, RADIXCHAR, THOUSEP, CRNCYSTR, D_T_FMT, D_FMT, T_FMT,
    AM_STR, PM_STR, CODESET, T_FMT_AMPM, ERA, ERA_D_FMT, ERA_D_T_FMT, ERA_T_FMT, ALT_DIGITS, YESEXPR, NOEXPR, _DATE_FMT)
PY_MODULE(locale, "_locale")(PyModule* module)
{
    return ADD_CONSTANTS(module, LC_CTYPE, LC_TIME, LC_COLLATE, LC_MONETARY, LC_MESSAGES, LC_NUMERIC, LC_ALL, CHAR_MAX) && module->add("Error", localeError()) && addLanguageConstants(module->dict);
}
DEF(locale, setlocale)(int category, const CString& locale) { return decodeStrictly(TRY_OR(return raise(localeError(), locale ? "unsupported locale setting" : "locale query failed"), setlocale(category, locale))); }
DEF(locale, localeconv)()
{
    PyDict* result = newDict();
#define ADD(convert, name) result->set(ID(name), TRY(convert(localeconv()->name)));
    auto monetary = std::bind_front(decodeAs, LC_MONETARY);
    ADD(monetary, int_curr_symbol) ADD(monetary, currency_symbol) ADD(monetary, mon_decimal_point) ADD(monetary, mon_thousands_sep) ADD(groupingOf, mon_grouping) ADD(decodeStrictly, positive_sign)
    ADD(decodeStrictly, negative_sign) ADD(pyInt, int_frac_digits) ADD(pyInt, frac_digits) ADD(pyInt, p_cs_precedes) ADD(pyInt, p_sep_by_space) ADD(pyInt, n_cs_precedes) ADD(pyInt, n_sep_by_space)
    ADD(pyInt, p_sign_posn) ADD(pyInt, n_sign_posn) ADD(decodeLocaleNumeric, decimal_point) ADD(decodeLocaleNumeric, thousands_sep) ADD(groupingOf, grouping)
#undef ADD
    return result;
}
DEF(locale, strcoll)(const Str& a, const Str& b) { return pyInt(wcscoll(TRY(toWide(a)).c_str(), TRY(toWide(b)).c_str())); }
DEF(locale, strxfrm)(const Str& text)
{
    std::wstring wide = TRY(toWide(text));
    std::u32string result(wcsxfrm(nullptr, wide.c_str(), 0), 0);
    wcsxfrm(reinterpret_cast<wchar_t*>(result.data()), wide.c_str(), result.size() + 1);
    StrBuilder builder;
    for (char32_t c : result)
        c > 0x10000 ? builder.append(static_cast<char32_t>(c >> 16 | 0x10000)), builder.append(static_cast<char32_t>(c & 0xffff)) : builder.append(c);
    return builder.finish();
}
DEF(locale, nl_langinfo)(int item)
{
    TRY(TRY(contains(LAZY(newSet(addLanguageConstants(newDict())->values())), pyInt(item))) || valueError("unsupported langinfo constant"));
    const char* text = nl_langinfo(item);
    std::string result = text;
#if defined(__GLIBC__)
    for (int count = 1; (item == ERA || (item == ALT_DIGITS && count < 100)) && *text && *(text += strlen(text) + 1); ++count)
        result.append(";").append(text);
#endif
    return decodeAs(item == CODESET ? LC_CTYPE : item == RADIXCHAR || item == THOUSEP ? LC_NUMERIC : item == CRNCYSTR ? LC_MONETARY : item == YESEXPR || item == NOEXPR ? LC_MESSAGES : LC_TIME, result);
}
DEF(locale, getencoding)() { return localeEncoding(); }
#if OS(LINUX) && !OS(ANDROID)
DEF(locale, gettext)(const CString& message) { return decodeStrictly(gettext(message)); }
DEF(locale, dgettext)(const std::optional<CString>& domain, const CString& message) { return decodeStrictly(dgettext(domain.value_or(CString()), message)); }
DEF(locale, dcgettext)(const std::optional<CString>& domain, const CString& message, int category) { return decodeStrictly(dcgettext(domain.value_or(CString()), message, category)); }
DEF(locale, textdomain)(const std::optional<CString>& domain) { return decodeStrictly(TRY_OR(return osError(), textdomain(domain.value_or(CString())))); }
DEF(locale, bindtextdomain)(const CString& domain, JSValue directory)
{
    const char* path = TRY(domain.length() || raise(localeError(), "domain must be a non-empty string")) && isNone(directory) ? nullptr : TRY(realFile(fsConvert(directory)))->chars();
    return decodeStrictly(TRY_OR(return osError(), bindtextdomain(domain, path)));
}
DEF(locale, bind_textdomain_codeset)(const CString& domain, const std::optional<CString>& codeset) { return newStrOrNone(bind_textdomain_codeset(domain, codeset.value_or(CString()))); }
#endif

#include "PyLocale.inc"

} // namespace JSC::Py
