/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#if ENABLE(AOT)

#include "AOTMachineTarget.h"
#include "AOTNativeTest.h"
#include "AOTRealmTestSupport.h"
#include "AOTStaticCode.h"
#include "JSCInlines.h"
#include "MacroAssembler.h"
#include "VMTrapsInlines.h"
#include <string>
#include <wtf/UnalignedAccess.h>

#if OS(LINUX) && !defined(BUN_HARDENED)
#include <sys/mman.h>
#endif

namespace JSC { namespace AOT {

namespace {

#if OS(LINUX) && !defined(BUN_HARDENED)

// "name:" labels a line, and "%name" stands for the number of that line.
std::string withLineNumbers(StringView source)
{
    HashMap<String, unsigned> numbers;
    std::string text;
    unsigned number = 0;
    for (StringView line : source.split('\n')) {
        size_t start = text.size();
        for (StringView word : line.split(' ')) {
            if (word.endsWith(':')) {
                numbers.set(word.left(word.length() - 1).toString(), number);
                continue;
            }
            if (word.startsWith('%')) {
                auto operand = numbers.getOptional(word.substring(1).toString());
                AOT_TEST_CHECK(operand);
                text += std::to_string(*operand);
            } else
                text.append(word.span8().begin(), word.span8().end());
            text += ' ';
        }
        if (text.size() == start)
            continue;
        text.back() = '\n';
        ++number;
    }
    return text;
}

class MappedStaticCode {
    WTF_MAKE_NONCOPYABLE(MappedStaticCode);
public:
    MappedStaticCode(std::initializer_list<String> sources)
    {
        auto texts = WTF::map(sources, [](const String& source) { return withLineNumbers(source); });
        auto views = texts.map([](const std::string& text) { return std::string_view(text); });
        // Only the table of addresses depends on where the code is.
        auto bytes = compileStaticCode(views.span(), 0);
        void* memory = mmap(nullptr, bytes.size(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        AOT_TEST_CHECK(memory != MAP_FAILED);
        m_code = unsafeMakeSpan(static_cast<uint8_t*>(memory), bytes.size());
        memcpySpan(m_code, bytes.span());
        AOT_TEST_CHECK(!mprotect(memory, m_code.size(), PROT_READ | PROT_EXEC));
        MacroAssembler::cacheFlush(memory, m_code.size());
    }

    ~MappedStaticCode() { munmap(m_code.data(), m_code.size()); }

    // Calls the first function.
    template<typename Result, typename... Arguments>
    Result call(Arguments... arguments) const
    {
        return std::bit_cast<Result (*)(Arguments...)>(&m_code[WTF::unalignedLoad<uint32_t>(m_code.data())])(arguments...);
    }

private:
    std::span<uint8_t> m_code;
};

// One function of what compileUnlinkedStaticCode() gives.
struct UnlinkedStaticFunction {
    struct Call {
        uint32_t end;
        uint32_t callee;
        uint32_t note;
        uint32_t handler;
    };
    // How many words of the frame there are of each kind.
    struct Words {
        unsigned anything { 0 };
        unsigned numbers { 0 };
        unsigned lowHalves { 0 };

        friend bool operator==(const Words&, const Words&) = default;
    };

    explicit UnlinkedStaticFunction(StringView source)
    {
        std::string text = withLineNumbers(source);
        auto bytes = compileUnlinkedStaticCode(std::array { std::string_view(text) });
        auto rest = bytes.span();
        auto next = [&] { return WTF::unalignedLoad<uint32_t>(consumeSpan(rest, sizeof(uint32_t)).data()); };
        size = next();
        bool hasRows = next() >> 8;
        uint32_t numberOfSaves = next();
        uint32_t numberOfCalls = next();
        while (numberOfSaves--) {
            savedRegisters.append(next());
            next();
        }
        while (numberOfCalls--)
            calls.append(Call { next(), next(), next(), next() });
        skip(rest, roundUpToMultipleOf<4>(size));
        uint32_t sizeOfSet = hasRows ? divideRoundedUp(next() - 1, 128u) : 0;
        while (!rest.empty()) {
            next();
            WTF::Vector<uint32_t> firstSet(sizeOfSet, [&](size_t) { return next(); });
            Words words;
            for (uint32_t first : firstSet) {
                uint32_t second = next();
                words.anything += std::popcount(first & ~second);
                words.numbers += std::popcount(first & second);
                words.lowHalves += std::popcount(~first & second);
            }
            rows.append(words);
        }
    }

    uint32_t size;
    WTF::Vector<uint32_t> savedRegisters;
    WTF::Vector<Call> calls;
    WTF::Vector<Words> rows;
};

using Words = UnlinkedStaticFunction::Words;

void testConstantsNeedNoPinnedRegister()
{
    for (int64_t bits : std::initializer_list<int64_t> { 5, 0xfffffffb, JSValue::NumberTag, JSValue::NumberTag + 7, JSValue::NotCellMask, JSValue::DoubleEncodeOffset }) {
        MappedStaticCode code { makeString("Block 0\nbits: Const i "_s, bits, "\nReturn %bits"_s) };
        AOT_TEST_CHECK(code.call<int64_t>() == bits);
    }
    AOT_TEST_CHECK(!Machine::t_followsCConvention);
}

void testArgumentsInRegistersAndOnTheStack()
{
    MappedStaticCode code { R"(
        Block 0
        Parameters i d i i i i i i i i w
        first: Get i 0
        fraction: Get d 1
        ninth: Get i 9
        tenth: Get w 10
        wide: SExt32 %tenth
        product: Mul %ninth %wide
        difference: Sub %product %first
        whole: IToD %difference
        sum: Add %whole %fraction
        Return %sum)"_s };
    int64_t unused = -1;
    AOT_TEST_CHECK(code.call<double>(int64_t { 1 }, 0.25, unused, unused, unused, unused, unused, unused, unused, int64_t { 100 }, -3) == -300.75);
}

void testVariablesThatALoopSwaps()
{
    MappedStaticCode fibonacci { R"(
        Block 0
        Parameters i
        zero: Const i 0
        one: Const i 1
        Set %zero 1
        Set %one 2
        Jump 1
        Block 1
        left: Get i 0
        previous: Get i 1
        Branch %left 2 3
        Block 2
        current: Get i 2
        next: Add %previous %current
        Set %current 1
        Set %next 2
        fewer: Sub %left %one
        Set %fewer 0
        Jump 1
        Block 3
        Return %previous)"_s };
    AOT_TEST_CHECK(!fibonacci.call<int64_t>(int64_t { 0 }));
    AOT_TEST_CHECK(fibonacci.call<int64_t>(int64_t { 50 }) == 12586269025);
}

void testLoopWithTwoEntriesSeesItsOwnStores()
{
    MappedStaticCode code { R"(
        Block 0
        Parameters i w
        address: Get i 0
        doublesFirst: Get w 1
        one: Const w 1
        Store %one %address 0 1
        Branch %doublesFirst 1 2
        Block 1
        before: Load w %address 0 1
        doubled: Add %before %before
        Store %doubled %address 0 1
        Jump 2
        Block 2
        latest: Load w %address 0 1
        more: Add %latest %one
        Store %more %address 0 1
        limit: Const w 40
        goesOn: LessThan %more %limit
        Branch %goesOn 1 3
        Block 3
        Return %more)"_s };
    int32_t word = 0;
    AOT_TEST_CHECK(code.call<int32_t>(&word, 1) == 63 && word == 63);
    AOT_TEST_CHECK(code.call<int32_t>(&word, 0) == 47 && word == 47);
}

constexpr unsigned moreWordsThanRegisters = 32;

// Loads all words of its argument in front of a call, and adds them to its result.
String sumAround(ASCIILiteral call)
{
    StringBuilder text;
    text.append("Block 0\nParameters i\nlist: Get i 0\n"_s);
    for (unsigned index = 0; index < moreWordsThanRegisters; ++index)
        text.append("word"_s, index, ": Load i %list "_s, 8 * index, " 1\n"_s);
    text.append("sum0: "_s, call, '\n');
    for (unsigned index = 0; index < moreWordsThanRegisters; ++index)
        text.append("sum"_s, index + 1, ": Add %sum"_s, index, " %word"_s, index, '\n');
    text.append("Return %sum"_s, moreWordsThanRegisters);
    return text.toString();
}

void testPinnedRegistersAreSavedLikeOthers()
{
    MappedStaticCode code { sumAround("Call i 1 %list"_s), sumAround("Call i 2"_s), "Block 0\nresult: Const i 7\nReturn %result"_s };
    WTF::Vector<int64_t> list(moreWordsThanRegisters, [](size_t index) { return int64_t { 256 } << index; });
    AOT_TEST_CHECK(code.call<int64_t>(list.span().data()) == 2 * 0xffffffff00 + 7);

    UnlinkedStaticFunction function(sumAround("Call i 1"_s));
    for (GPRReg reg : { instanceGPR, cellCageBaseGPR })
        AOT_TEST_CHECK(function.savedRegisters.contains(static_cast<uint32_t>(reg)));
}

void testCallsHandlersAndSitesAreListed()
{
    UnlinkedStaticFunction function(R"(
        Block 0
        Parameters i
        address: Get i 0
        loaded: Site 32 Load i %address 8 1
        result: Invoke i 5 9 1 -2 %loaded
        Block 1
        Return %result
        Block 2
        failure: Const i -1
        Return %failure)"_s);
    AOT_TEST_CHECK(function.calls.size() == 2);
    auto [site, call] = std::pair { function.calls[0], function.calls[1] };
    AOT_TEST_CHECK(!site.callee && site.note == 32 + (isARM64() ? 4u : 5u) && !site.handler);
    AOT_TEST_CHECK(call.callee == 5 && call.note == 9);
    AOT_TEST_CHECK(site.end < call.end && call.end < call.handler && call.handler < function.size);
}

void testValueIsLiveUntilItsLastUse()
{
    for (auto [type, expected] : { std::pair { "i"_s, Words { .anything = 2 } }, { "iN"_s, Words { .numbers = 2 } }, { "iV"_s, Words { .numbers = 1, .lowHalves = 1 } } }) {
        UnlinkedStaticFunction function(makeString("Block 0\nParameters "_s, type, "\nvalue: Get i 0\nCall v 1\nCall v 2 %value\nCall v 3\nReturn"_s));
        AOT_TEST_CHECK((function.rows == WTF::Vector<Words> { expected, { }, { } }));
    }
}

void testValueThatOnlyAHandlerReadsIsLive()
{
    UnlinkedStaticFunction function(R"(
        Block 0
        Parameters i
        value: Get i 0
        Invoke v 1 1 1 -2
        Block 1
        result: Call i 2
        Return %result
        Block 2
        Return %value)"_s);
    AOT_TEST_CHECK((function.rows == WTF::Vector<Words> { { .anything = 2 }, { } }));
}

void testSlotIsLiveFromItsFirstUseToTheEndOfItsLifetime()
{
    auto rowsWith = [](ASCIILiteral slot) {
        return UnlinkedStaticFunction(makeString("Block 0\nslot: "_s, slot, "\nCall v@1 1\nCall v@2 1 %slot\nCall v@3 1\nCall v@4 1\nReturn"_s)).rows;
    };
    constexpr Words live { .anything = 4 };
    AOT_TEST_CHECK((rowsWith("Slot 16"_s) == WTF::Vector<Words> { { }, live, live, live }));
    AOT_TEST_CHECK((rowsWith("Slot 16 0 0 0 1 4"_s) == WTF::Vector<Words> { { }, live, live, { } }));
}

#endif // OS(LINUX) && !defined(BUN_HARDENED)

void testOnlyATerminationRaisesTheStackLimit()
{
    constexpr uintptr_t usual = 4096;
    // It stays registered.
    static uintptr_t limit = usual;
    Realms realms;
    VM& vm = realms.vm();
    setStaticStackLimit(vm, limit);

    vm.traps().fireTrap(VMTraps::NeedShellTimeoutCheck);
    AOT_TEST_CHECK(limit == usual);
    // The thread has been asked to stop already.
    vm.notifyNeedTermination();
    AOT_TEST_CHECK(limit == std::numeric_limits<uintptr_t>::max());
    AOT_TEST_CHECK(vm.cancelTermination());
    AOT_TEST_CHECK(limit == usual);
    vm.traps().clearTrap(VMTraps::NeedShellTimeoutCheck);
}

} // namespace

std::span<const NativeTest> staticCodeTests()
{
    static constexpr NativeTest tests[] = {
#if OS(LINUX) && !defined(BUN_HARDENED)
        { "static-code/constants-need-no-pinned-register"_s, testConstantsNeedNoPinnedRegister },
        { "static-code/arguments-in-registers-and-on-the-stack"_s, testArgumentsInRegistersAndOnTheStack },
        { "static-code/variables-that-a-loop-swaps"_s, testVariablesThatALoopSwaps },
        { "static-code/a-loop-with-two-entries-sees-its-own-stores"_s, testLoopWithTwoEntriesSeesItsOwnStores },
        { "static-code/pinned-registers-are-saved-like-others"_s, testPinnedRegistersAreSavedLikeOthers },
        { "static-code/calls-handlers-and-sites-are-listed"_s, testCallsHandlersAndSitesAreListed },
        { "static-code/a-value-is-live-until-its-last-use"_s, testValueIsLiveUntilItsLastUse },
        { "static-code/a-value-that-only-a-handler-reads-is-live"_s, testValueThatOnlyAHandlerReadsIsLive },
        { "static-code/a-slot-is-live-from-its-first-use-to-the-end-of-its-lifetime"_s, testSlotIsLiveFromItsFirstUseToTheEndOfItsLifetime },
#endif
        { "static-code/only-a-termination-raises-the-stack-limit"_s, testOnlyATerminationRaisesTheStackLimit },
    };
    return tests;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
