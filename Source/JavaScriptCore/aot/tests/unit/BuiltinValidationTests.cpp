/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRealmTestSupport.h"

#if ENABLE(AOT)

#include "AOTBuiltinCells.h"
#include "AOTBuiltinTable.h"
#include "AOTBuiltinTableBindings.h"
#include "AOTBuiltinTableRealm.h"
#include "AOTChildProcess.h"
#include "AOTLoadedProgramTestSupport.h"
#include "AOTTemporaryFile.h"
#include "AOTVector.h"
#include "JSCInlines.h"
#include "Options.h"
#include <algorithm>
#include <span>
#include <wtf/BitVector.h>
#include <wtf/DataLog.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/WTFString.h>

namespace JSC { namespace AOT {

std::span<const NativeTest> builtinValidationTests();

namespace {

struct ReportedChange {
    ASCIILiteral change;
    NamedBuiltin builtin;
    ASCIILiteral mismatch;
};

struct BoolOptionOfEngine {
    ASCIILiteral name;
    bool value;
};

struct RowThatOptionTakesAway {
    ASCIILiteral option;
    ASCIILiteral row;
};

} // anonymous namespace

// An option adds each of these to an object of which the table says that it lists every member, and none has a row yet.
// A row for one takes the marks IsAddedByOption and MayBeAbsent, and its line here goes.
static constexpr ASCIILiteral membersThatOptionAddsWithoutRow[] = {
    // useBigIntMathMethods
    "BigInt.abs"_s, "BigInt.cbrt"_s, "BigInt.max"_s, "BigInt.min"_s, "BigInt.pow"_s, "BigInt.sign"_s, "BigInt.sqrt"_s,
    // usePromiseIsPromise
    "Promise.isPromise"_s,
    // useWasmJSTypes
    "WebAssembly.Global.prototype.type"_s, "WebAssembly.Memory.prototype.type"_s, "WebAssembly.Table.prototype.type"_s, "WebAssembly.Tag.prototype.type"_s,
};

// An option takes each of these away, and its row does not say that it may be absent: in a realm without one, compiled code that reads it
// stops the process or answers as if the member were there. No row joins this list. A row leaves it when it takes the mark,
// or when a process that runs compiled code no longer takes its option.
static constexpr ASCIILiteral rowsThatOptionTakesAwayWithoutMark[] = {
    // useExplicitResourceManagement
    "%AsyncIterator%.prototype[Symbol.asyncDispose]"_s, "Iterator.prototype[Symbol.dispose]"_s,
    // useIteratorIncludes
    "Iterator.prototype.includes"_s,
    // useIteratorJoin
    "Iterator.prototype.join"_s,
    // useJSONSourceTextAccess
    "JSON.isRawJSON"_s, "JSON.rawJSON"_s,
    // useTemporal
    "Date.prototype.toTemporalInstant"_s,
    // useWasmMemoryToBufferAPIs
    "WebAssembly.Memory.prototype.toFixedLengthBuffer"_s, "WebAssembly.Memory.prototype.toResizableBuffer"_s,
};

// A realm that agrees with the table prints nothing, and so does a process that took no option or compared no realm.
// The process of each of these options names its row among what its realm lacks.
static constexpr RowThatOptionTakesAway rowsThatRealmOfOptionLacks[] = {
    { "alwaysUseSharedArrayBuffer"_s, "SharedArrayBuffer"_s },
    { "useIteratorChunking"_s, "Iterator.prototype.chunks"_s },
    { "useJointIteration"_s, "Iterator.zip"_s },
    { "useTemporal"_s, "Temporal"_s },
    { "useWasm"_s, "WebAssembly"_s },
};

// The realm can make the class of each of these without the global name, so a realm without the name is no realm without the class:
// the lock of the built-ins does not take it for what the realm lacks, and what lies below it keeps its cells.
static constexpr NamedBuiltin rowsWhoseClassRealmMakesWithoutName[] = { Builtins::SharedArrayBuffer };

static constexpr ASCIILiteral headOfLineAboutRowAndRealm = "the table and the realm part: "_s;
static constexpr ASCIILiteral headOfLineAboutAbsentRow = "the realm lacks: "_s;
static constexpr ASCIILiteral headOfLineAboutMemberWithoutRow = "the realm has without a row: "_s;
static constexpr ASCIILiteral headOfLineAboutRowNotNoted = "the lock did not take for absent: "_s;

static String mismatchOf(BuiltinID id, ASCIILiteral mismatch)
{
    return makeString(BuiltinTable::singleton().textOf(id), ": "_s, mismatch);
}

static void checkMismatches(JSGlobalObject* realm, ASCIILiteral change, const Vector<String>& expected)
{
    Vector<String> mismatches = BuiltinTable::singleton().mismatches(realm);
    bool isAsExpected = mismatches.size() == expected.size() && std::ranges::all_of(expected, [&](const String& mismatch) {
        return mismatches.contains(mismatch);
    });
    if (isAsExpected)
        return;
    for (const String& mismatch : expected)
        dataLogLn("expected: ", mismatch);
    for (const String& mismatch : mismatches)
        dataLogLn("reported: ", mismatch);
    failNativeTest(__FILE__, __LINE__, change.characters());
}

static void checkChange(ASCIILiteral change, const Vector<String>& expected)
{
    Realms realms;
    realms.evaluate(realms.plain(), change);
    checkMismatches(realms.plain(), change, expected);
}

static void checkChanges(std::span<const ReportedChange> changes)
{
    for (const ReportedChange& reported : changes)
        checkChange(reported.change, { mismatchOf(reported.builtin, reported.mismatch) });
}

static void testFreshRealmsAgree()
{
    Realms realms;
    checkMismatches(realms.plain(), "a realm that nothing has changed"_s, { });
    checkMismatches(realms.locked(), "a realm whose always-locked built-ins are immutable"_s, { });
    checkMismatches(realms.plain(), "a realm that was compared before"_s, { });
}

static void testEntriesAreNamedByPath()
{
    const BuiltinTable& table = BuiltinTable::singleton();
    AOT_TEST_CHECK(table.textOf(Builtins::ArrayPrototypePush) == "Array.prototype.push"_s);
    AOT_TEST_CHECK(table.textOf(Builtins::MathPI) == "Math.PI"_s);
    AOT_TEST_CHECK(table.textOf(Builtins::ObjectPrototype) == "Object.prototype"_s);
}

static void testDeletedGlobalIsReported()
{
    static constexpr ReportedChange changes[] = {
        { "delete globalThis.Map"_s, Builtins::Map, "is missing"_s },
        { "delete globalThis.SharedArrayBuffer"_s, Builtins::SharedArrayBuffer, "is missing"_s },
    };
    checkChanges(changes);
}

static void testChangedMethodsAreReported()
{
    static constexpr ReportedChange changes[] = {
        { "delete Array.prototype.push"_s, Builtins::ArrayPrototypePush, "is missing"_s },
        { "Array.prototype.push = 1"_s, Builtins::ArrayPrototypePush, "is not an object"_s },
        { "Object.defineProperty(Array.prototype, 'push', { get() { return 1 } })"_s, Builtins::ArrayPrototypePush, "is an accessor"_s },
        { "Array.prototype.push = function () { }"_s, Builtins::ArrayPrototypePush, "has another kind of callee than the table says"_s },
        { "Object.defineProperty(Array.prototype.push, 'length', { value: 7 })"_s, Builtins::ArrayPrototypePush, "has another length than the table says"_s },
    };
    checkChanges(changes);

    const BuiltinTable& table = BuiltinTable::singleton();
    checkChange("Array.prototype.push = Array.prototype.pop"_s, {
        mismatchOf(Builtins::ArrayPrototypePush, "has another native function than the table says"_s),
        makeString(table.textOf(Builtins::ArrayPrototypePush), ": is the same object as "_s, table.textOf(Builtins::ArrayPrototypePop), ", which the table does not say"_s),
    });
}

static void testChangedAccessorsAreReported()
{
    static constexpr ReportedChange changes[] = {
        { "delete ArrayBuffer.prototype.byteLength"_s, Builtins::ArrayBufferPrototypeByteLength, "is missing"_s },
        { "Object.defineProperty(ArrayBuffer.prototype, 'byteLength', { get() { return 0 } })"_s, Builtins::ArrayBufferPrototypeByteLength, "has another kind of callee than the table says"_s },
        { "Object.defineProperty(ArrayBuffer.prototype, 'byteLength', { get: undefined })"_s, Builtins::ArrayBufferPrototypeByteLength, "has no getter"_s },
        { "Object.defineProperty(ArrayBuffer.prototype, 'byteLength', { value: 1 })"_s, Builtins::ArrayBufferPrototypeByteLength, "is not an accessor"_s },
        { "Object.defineProperty(ArrayBuffer.prototype, 'byteLength', { set(value) { } })"_s, Builtins::ArrayBufferPrototypeByteLength, "has a setter, and the table says it has none"_s },
    };
    checkChanges(changes);
}

static void testChangedConstantIsReported()
{
    const BuiltinTable& table = BuiltinTable::singleton();
    std::optional<double> pi = table.numberOf(Builtins::MathPI);
    AOT_TEST_CHECK(pi);

    Realms realms;
    VM& vm = realms.vm();
    realms.object(realms.plain(), "Math"_s)->putDirect(vm, Identifier::fromString(vm, "PI"_s), jsNumber(3), static_cast<unsigned>(PropertyAttribute::DontEnum));
    checkMismatches(realms.plain(), "Math.PI is 3"_s, { makeString(table.textOf(Builtins::MathPI), ": is not "_s, *pi) });
}

static void testChangedPrototypeIsReported()
{
    static constexpr ReportedChange changes[] = {
        { "Object.setPrototypeOf(Map.prototype, null)"_s, Builtins::MapPrototype, "inherits from another object than the table says"_s },
        { "Object.setPrototypeOf(Map.prototype, Set.prototype)"_s, Builtins::MapPrototype, "inherits from another object than the table says"_s },
    };
    checkChanges(changes);
}

static void testMemberMadeEnumerableIsReported()
{
    static constexpr ReportedChange changes[] = {
        { "Object.defineProperty(Array.prototype, 'push', { enumerable: true })"_s, Builtins::ArrayPrototypePush, "is enumerable, and the table says that no loop over names lists it"_s },
        { "Object.defineProperty(Function.prototype, 'apply', { enumerable: true })"_s, Builtins::FunctionPrototypeApply, "is enumerable, and the table says that no loop over names lists it"_s },
    };
    checkChanges(changes);
    const BuiltinTable& table = BuiltinTable::singleton();
    AOT_TEST_CHECK(table.at(Builtins::WebAssemblyMemoryPrototypeGrow).canBeListed);
    AOT_TEST_CHECK(table.at(Builtins::WebAssemblyMemoryPrototypeToResizableBuffer).canBeListed);
    AOT_TEST_CHECK(table.at(Builtins::ErrorStackTraceLimit).canBeListed);
}

static void testHiddenRootsAreFound()
{
    Realms realms;
    const BuiltinTable& table = BuiltinTable::singleton();
    unsigned hiddenRootCount = 0;
    for (unsigned index = 0; index < table.builtinCount(); ++index) {
        BuiltinID id(index);
        const Builtin& builtin = table.at(id);
        if (builtin.holder || id == Builtins::GlobalThis || builtin.origin != BuiltinOrigin::Engine || builtin.scope != BuiltinScope::Realm)
            continue;
        for (JSGlobalObject* realm : { realms.plain(), realms.locked() }) {
            auto found = findInRealm(realm, BuiltinCellKey::object(id));
            AOT_TEST_CHECK(found.has_value() && (*found)->isObject());
            AOT_TEST_CHECK(getByPath(realm, id) == JSValue(*found));
        }
        ++hiddenRootCount;
    }
    AOT_TEST_CHECK(hiddenRootCount >= 15);
}

static void testUnlistedMembersAreReported()
{
    const BuiltinTable& table = BuiltinTable::singleton();
    AOT_TEST_CHECK(table.at(Builtins::ArrayPrototype).flags.contains(BuiltinFlag::ListsAllMembers));
    AOT_TEST_CHECK(!table.at(Builtins::GlobalThis).flags.contains(BuiltinFlag::ListsAllMembers));
    checkChange("Array.prototype.extra = 1; Array.prototype[Symbol.match] = 1; globalThis.extra = 1"_s, {
        "Array.prototype.extra: is not in the table"_s,
        "Array.prototype[Symbol.match]: is not in the table"_s,
    });
}

static void testAdditionsToObjectPrototypeAreReported()
{
    checkChange("Object.prototype[Symbol.match] = 1"_s, { "Object.prototype[Symbol.match]: is not in the table"_s });
    checkChange("Object.prototype.extra = 1"_s, { "Object.prototype.extra: is not in the table"_s });
}

static void testEntryThatIsAnInstanceOfAnotherClassIsReported()
{
    checkChange("const replaced = new Map; Object.setPrototypeOf(replaced, Object.prototype); for (const key of Reflect.ownKeys(Reflect)) Object.defineProperty(replaced, key, Object.getOwnPropertyDescriptor(Reflect, key)); Object.defineProperty(globalThis, 'Reflect', { value: replaced })"_s, {
        mismatchOf(Builtins::Reflect, "passes the instance test of Map, and the table says it is no instance"_s),
    });
}

static void testCellOfAnotherTypeIsNoInstanceOfClassThatSharesItsCellType()
{
    const BuiltinTable& table = BuiltinTable::singleton();
    Realms realms;
    AOT_TEST_CHECK(table.at(BuiltinClasses::Object).instanceTest == BuiltinInstanceTest::None);
    AOT_TEST_CHECK(passesInstanceTest(table, BuiltinClasses::Object, realms.object(realms.plain(), "[]"_s)) == std::optional(false));
    AOT_TEST_CHECK(passesInstanceTest(table, BuiltinClasses::Object, realms.object(realms.plain(), "Math"_s)) == std::optional(false));
    AOT_TEST_CHECK(!passesInstanceTest(table, BuiltinClasses::Object, realms.object(realms.plain(), "Object.create(null)"_s)));
    AOT_TEST_CHECK(!passesInstanceTest(table, BuiltinClasses::Iterator, realms.object(realms.plain(), "[]"_s)));
}

// Compiled code takes a row without the mark MayBeAbsent for what every realm has: it answers a read of the member when it is built,
// and it stops the process where it looks for the member's cell and finds none.
static void testRowThatRealmLacksSaysThatItMayBeAbsent()
{
    const BuiltinTable& table = BuiltinTable::singleton();
    Vector<String> rowsThatMayBeAbsent;
    for (ASCIILiteral row : rowsThatOptionTakesAwayWithoutMark)
        rowsThatMayBeAbsent.append(String(row));
    for (unsigned index = 0; index < table.builtinCount(); ++index) {
        if (!table.has(BuiltinMark::MayBeAbsent, BuiltinID(index)))
            continue;
        String row = table.textOf(BuiltinID(index));
        if (rowsThatMayBeAbsent.contains(row)) {
            dataLogLn(row, " says that it may be absent: its line in rowsThatOptionTakesAwayWithoutMark goes");
            failNativeTest(__FILE__, __LINE__, "no row of rowsThatOptionTakesAwayWithoutMark has the mark");
        }
        rowsThatMayBeAbsent.append(WTF::move(row));
    }
    auto rowThatIsAbsent = [&](const String& mismatch) -> String {
        for (const String& row : rowsThatMayBeAbsent) {
            if (mismatch == makeString(row, ": is missing"_s) || mismatch == makeString(row, ": is not an object"_s))
                return row;
        }
        return { };
    };
    auto memberWithoutRow = [&](const String& mismatch) -> ASCIILiteral {
        for (ASCIILiteral member : membersThatOptionAddsWithoutRow) {
            if (mismatch == makeString(member, ": is not in the table"_s))
                return member;
        }
        return { };
    };

    Realms realms;
    Vector<String> seen;
    bool everyRowAgrees = true;
    for (JSGlobalObject* realm : { realms.plain(), realms.locked() }) {
        for (const String& mismatch : table.mismatches(realm)) {
            if (seen.contains(mismatch))
                continue;
            seen.append(mismatch);
            if (ASCIILiteral member = memberWithoutRow(mismatch); !member.isNull()) {
                dataLogLn(headOfLineAboutMemberWithoutRow, member);
                continue;
            }
            if (String row = rowThatIsAbsent(mismatch); !row.isNull()) {
                dataLogLn(headOfLineAboutAbsentRow, row);
                continue;
            }
            dataLogLn(headOfLineAboutRowAndRealm, mismatch);
            everyRowAgrees = false;
        }
    }
    AOT_TEST_CHECK(everyRowAgrees);
}

static constexpr ASCIILiteral programThatLocksBuiltins = R"IR(module m0 path="/main.js" displayPath="main.js" body=f0
entry module=m0
function f0 name="main" kind=Module results=[{type=anything}] {
    Return
}
)IR"_s;

static constexpr ASCIILiteral lockTakesForAbsentTest = "builtin-validation/the-lock-takes-for-absent-what-the-realm-lacks-and-rows-lie-below"_s;

// The mark says of one row that a realm may lack it. A program has cells for the rows below as well, and no mark stands on those:
// the lock of the built-ins takes the whole of what lies below for absent, or a lookup there stops the process.
static void checkLockTakesForAbsentWhatRealmLacks(LoadedProgram& program)
{
    const BuiltinTable& table = BuiltinTable::singleton();
    const BuiltinCells& cells = *program.state().builtinCells;
    bool everyRowIsTaken = true;
    for (const BuiltinMarkedEntry& marked : table.marked(BuiltinMark::MayBeAbsent)) {
        BuiltinID row = marked.builtin;
        if (!table.at(row).memberCount || !BuiltinBindings::provides(table.at(row).origin) || std::ranges::contains(rowsWhoseClassRealmMakesWithoutName, row))
            continue;
        if (findInRealm(program.realm(), BuiltinCellKey::object(row)) || cells.liesAtOrBelowWhatRealmLacks(row))
            continue;
        dataLogLn(headOfLineAboutRowNotNoted, table.textOf(row));
        everyRowIsTaken = false;
    }
    AOT_TEST_CHECK(everyRowIsTaken);
}

static void testLockTakesForAbsentWhatRealmLacks()
{
    runWithLoadedProgram(lockTakesForAbsentTest, programThatLocksBuiltins, checkLockTakesForAbsentWhatRealmLacks);
}

// Which rows an option takes away does not hang on the platform, and a process of testaot starts slowly on some: Linux asks.
#if OS(LINUX)
static void appendOptionIfBool(Vector<BoolOptionOfEngine>& options, ASCIILiteral name, bool value)
{
    options.append({ name, value });
}

template<typename OtherType>
static void appendOptionIfBool(Vector<BoolOptionOfEngine>&, ASCIILiteral, const OtherType&)
{
}

#define AOT_APPEND_OPTION_IF_BOOL(type_, name_, defaultValue_, availability_, description_) appendOptionIfBool(options, #name_ ## _s, Options::name_());

// From the engine's own list, so that an option which somebody adds is flipped too.
static Vector<BoolOptionOfEngine> boolOptionsOfEngine()
{
    Vector<BoolOptionOfEngine> options;
    FOR_EACH_JSC_OPTION(AOT_APPEND_OPTION_IF_BOOL)
    return options;
}

// Each of these switches a part of the language or of its library on or off, and that is all it is for: its process has a realm to compare.
static Vector<BoolOptionOfEngine> optionsThatSwitchFeatures()
{
    Vector<BoolOptionOfEngine> options;
    FOR_EACH_JSC_WEB_PREFERENCE_OPTION(AOT_APPEND_OPTION_IF_BOOL)
    options.append({ "alwaysUseSharedArrayBuffer"_s, Options::alwaysUseSharedArrayBuffer() });
    options.append({ "useWasm"_s, Options::useWasm() });
    return options;
}

#undef AOT_APPEND_OPTION_IF_BOOL

static ASCIILiteral nameOfValidationTest(void (*run)())
{
    for (const NativeTest& test : builtinValidationTests()) {
        if (test.run == run)
            return test.name;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

static bool processSays(const String& output, ASCIILiteral head, ASCIILiteral name)
{
    return output.contains(makeString(head, name, '\n'));
}

// JSGlobalObject::init() and the prototypes lay many members on their objects only under an option: `if (Options::useTemporal())`.
// Whoever writes the row of such a member sees it in every realm of his own, so only a realm without it tells that the row lacks the mark.
// Each Bool option gets a process of its own in which it alone is the other way round. The others are as in a process that runs a compiled
// program and has the global SharedArrayBuffer.
//
// The first process of an option compares the table with a realm: a row that the realm lacks has the mark. Where it lacks a row, a second
// process loads a program and asks the lock of its built-ins: what the realm lacks and has rows below it is taken for absent.
//
// This is about rows. What an option does to compiled code itself is not seen here: a process that runs a compiled program still takes
// allowDoubleShape=0, under which compiled code reads wrong numbers, and alwaysHaveABadTime=1, under which the lock refuses Array.prototype.
// A process that ends without a line about a row compared no realm: this build does not take the option, or nothing runs with it.
// Its option is printed, and no option that switches a feature may be one of these.
static void testNoOptionTakesAwayRowThatMustBeThere()
{
    ASCIILiteral testOfOneRealm = nameOfValidationTest(testRowThatRealmLacksSaysThatItMayBeAbsent);
    ChildProcessLauncher launcher(String(programPath()), { });
    TemporaryFile image(".image"_s, compileProgramText(programThatLocksBuiltins).span());
    Vector<BoolOptionOfEngine> options = boolOptionsOfEngine();
    Vector<BoolOptionOfEngine> switchesOfFeatures = optionsThatSwitchFeatures();
    unsigned numberOfRealmsCompared = 0;
    bool everyRealmAgrees = true;
    bool everySwitchOfFeatureCompared = true;
    BitVector rowsWithoutMarkThatRealmLacked;
    BitVector rowsThatRealmOfOptionLacked;
    BitVector membersWithoutRowThatRealmHad;
    for (const BoolOptionOfEngine& option : options) {
        bool isOnInEveryProcess = option.name == "useAOT"_s || option.name == "alwaysUseSharedArrayBuffer"_s;
        String flipped = makeString("--"_s, option.name, '=', option.value || isOnInEveryProcess ? "0"_s : "1"_s);
        Vector<String> arguments { String(nativeSubcommandName), String(singleProcessFlag), String(testOfOneRealm), "--useAOT=true"_s, "--alwaysUseSharedArrayBuffer=1"_s, flipped };
        ChildProcessResult result = launcher.run(arguments.span());
        bool agrees = result.exitedWith(0);
        if (!agrees && !result.output.contains(headOfLineAboutRowAndRealm)) {
            dataLogLn("The process with ", flipped, " compared no realm: it ", result.description());
            if (switchesOfFeatures.containsIf([&](const BoolOptionOfEngine& feature) { return feature.name == option.name; })) {
                dataLogLn(result.output);
                everySwitchOfFeatureCompared = false;
            }
            continue;
        }
        ++numberOfRealmsCompared;
        for (unsigned index = 0; index < std::size(rowsThatOptionTakesAwayWithoutMark); ++index) {
            if (processSays(result.output, headOfLineAboutAbsentRow, rowsThatOptionTakesAwayWithoutMark[index]))
                rowsWithoutMarkThatRealmLacked.set(index);
        }
        for (unsigned index = 0; index < std::size(rowsThatRealmOfOptionLacks); ++index) {
            if (rowsThatRealmOfOptionLacks[index].option == option.name && processSays(result.output, headOfLineAboutAbsentRow, rowsThatRealmOfOptionLacks[index].row))
                rowsThatRealmOfOptionLacked.set(index);
        }
        for (unsigned index = 0; index < std::size(membersThatOptionAddsWithoutRow); ++index) {
            if (processSays(result.output, headOfLineAboutMemberWithoutRow, membersThatOptionAddsWithoutRow[index]))
                membersWithoutRowThatRealmHad.set(index);
        }
        if (!agrees) {
            everyRealmAgrees = false;
            dataLogLn(result.output);
            dataLogLn("The process with ", flipped, " ", result.description());
            continue;
        }
        if (!result.output.contains(headOfLineAboutAbsentRow))
            continue;
        Vector<String> argumentsWithProgram { String(nativeSubcommandName), String(singleProcessFlag), String(lockTakesForAbsentTest), makeString("--aotImagePath="_s, image.path()), "--alwaysUseSharedArrayBuffer=1"_s, flipped };
        ChildProcessResult withProgram = launcher.run(argumentsWithProgram.span());
        if (withProgram.exitedWith(0))
            continue;
        everyRealmAgrees = false;
        dataLogLn(withProgram.output);
        dataLogLn("The process with ", flipped, " and a program ", withProgram.description());
    }
    AOT_TEST_CHECK(everyRealmAgrees);
    AOT_TEST_CHECK(everySwitchOfFeatureCompared);
    AOT_TEST_CHECK(numberOfRealmsCompared * 2 > options.size());
    for (unsigned index = 0; index < std::size(rowsThatRealmOfOptionLacks); ++index) {
        if (rowsThatRealmOfOptionLacked.get(index))
            continue;
        dataLogLn("No process in which ", rowsThatRealmOfOptionLacks[index].option, " is the other way round says that its realm lacks ", rowsThatRealmOfOptionLacks[index].row);
        failNativeTest(__FILE__, __LINE__, "every row of rowsThatRealmOfOptionLacks is absent under its option");
    }
    for (unsigned index = 0; index < std::size(rowsThatOptionTakesAwayWithoutMark); ++index) {
        if (rowsWithoutMarkThatRealmLacked.get(index))
            continue;
        dataLogLn("No option takes ", rowsThatOptionTakesAwayWithoutMark[index], " away: its line in rowsThatOptionTakesAwayWithoutMark goes");
        failNativeTest(__FILE__, __LINE__, "every row of rowsThatOptionTakesAwayWithoutMark is absent under an option");
    }
    for (unsigned index = 0; index < std::size(membersThatOptionAddsWithoutRow); ++index) {
        if (membersWithoutRowThatRealmHad.get(index))
            continue;
        dataLogLn("No option adds ", membersThatOptionAddsWithoutRow[index], " without a row: its line in membersThatOptionAddsWithoutRow goes");
        failNativeTest(__FILE__, __LINE__, "every member of membersThatOptionAddsWithoutRow is there under an option and has no row");
    }
}
#endif

static void runWithOptionalGlobals(ASCIILiteral testName, void (*body)())
{
    if (Options::alwaysUseSharedArrayBuffer()) {
        body();
        return;
    }
    ChildProcessLauncher launcher(String(programPath()), { });
    Vector<String> arguments { String(nativeSubcommandName), String(singleProcessFlag), String(testName), "--alwaysUseSharedArrayBuffer=1"_s };
    ChildProcessResult result = launcher.run(arguments.span());
    if (result.exitedWith(0))
        return;
    dataLogLn(result.output);
    dataLogLn("The process whose realms have SharedArrayBuffer ", result.description());
    failNativeTest(__FILE__, __LINE__, testName.characters());
}

template<void (*body)()>
static void withOptionalGlobals()
{
    for (const NativeTest& test : builtinValidationTests()) {
        if (test.run == &withOptionalGlobals<body>) {
            runWithOptionalGlobals(test.name, body);
            return;
        }
    }
    RELEASE_ASSERT_NOT_REACHED();
}

std::span<const NativeTest> builtinValidationTests()
{
    static constexpr NativeTest tests[] = {
        { "builtin-validation/fresh-realms-agree"_s, withOptionalGlobals<testFreshRealmsAgree> },
        { "builtin-validation/entries-are-named-by-path"_s, testEntriesAreNamedByPath },
        { "builtin-validation/deleted-global-is-reported"_s, withOptionalGlobals<testDeletedGlobalIsReported> },
        { "builtin-validation/changed-methods-are-reported"_s, withOptionalGlobals<testChangedMethodsAreReported> },
        { "builtin-validation/changed-accessors-are-reported"_s, withOptionalGlobals<testChangedAccessorsAreReported> },
        { "builtin-validation/changed-constant-is-reported"_s, withOptionalGlobals<testChangedConstantIsReported> },
        { "builtin-validation/changed-prototype-is-reported"_s, withOptionalGlobals<testChangedPrototypeIsReported> },
        { "builtin-validation/member-made-enumerable-is-reported"_s, withOptionalGlobals<testMemberMadeEnumerableIsReported> },
        { "builtin-validation/hidden-roots-are-found"_s, withOptionalGlobals<testHiddenRootsAreFound> },
        { "builtin-validation/unlisted-members-are-reported"_s, withOptionalGlobals<testUnlistedMembersAreReported> },
        { "builtin-validation/additions-to-object-prototype-are-reported"_s, withOptionalGlobals<testAdditionsToObjectPrototypeAreReported> },
        { "builtin-validation/entry-that-is-an-instance-of-another-class-is-reported"_s, withOptionalGlobals<testEntryThatIsAnInstanceOfAnotherClassIsReported> },
        { "builtin-validation/cell-of-another-type-is-no-instance-of-class-that-shares-its-cell-type"_s, testCellOfAnotherTypeIsNoInstanceOfClassThatSharesItsCellType },
        { "builtin-validation/a-row-that-the-realm-lacks-says-that-it-may-be-absent"_s, testRowThatRealmLacksSaysThatItMayBeAbsent },
        { lockTakesForAbsentTest, testLockTakesForAbsentWhatRealmLacks },
#if OS(LINUX)
        { "builtin-validation/no-option-takes-away-a-row-that-must-be-there"_s, testNoOptionTakesAwayRowThatMustBeThere },
#endif
    };
    return tests;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
