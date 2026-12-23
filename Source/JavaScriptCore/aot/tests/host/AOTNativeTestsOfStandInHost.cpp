/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTNativeTest.h"

#if ENABLE(AOT)

#include "AOTFacts.h"
#include "AOTIRParser.h"
#include "AOTIRPrinter.h"
#include "AOTProgramFile.h"
#include "AOTRemovableFeature.h"
#include "AOTTestHarness.h"
#include "AOTThreads.h"
#include <wtf/StringPrintStream.h>
#include <wtf/text/MakeString.h>

namespace JSC { namespace AOT {

using namespace Typed;

// classes.builtins.ts: the constructor of each class of streams uses IntlOther, and IntlCollation where the text "brotli" is its first operand. A host has
// features of its own for such a class and `features` prints them as numbers, so no IR test can name them under both tables.

// What `features` prints of the built-ins whose name starts with `subject`, in a module that runs `statements` behind `v0 = Builtin builtin=GlobalThis`.
static String usesOf(ASCIILiteral subject, ASCIILiteral statements)
{
    String text = makeString(
        "module m0 path=\"main.js\" displayPath=\"main.js\" body=f0\n"
        "entry module=m0\n"
        "function f0 module=m0 kind=Module thisType={type=anything} results=[{type=anything}] {\n"
        "  b0():\n"
        "    v0 = Builtin builtin=GlobalThis\n"_s,
        statements,
        "    Return\n"
        "}\n"_s);
    StringPrintStream out;
    runOnBuildThread([&] {
        Wire::CompileOptions options = makeOptionsOfTestedProgram();
        BuildContext build(options);
        std::unique_ptr<Program> parsed = parseProgram(withStandInLibrary(text), build);
        AOT_TEST_CHECK(parsed);
        StagedBuild stages(WTF::move(parsed), build);
        const Facts* facts = stages.facts();
        AOT_TEST_CHECK(facts);
        for (const FeatureUseRecord& record : facts->featureUses()) {
            ASCIILiteral feature = record.feature == static_cast<uint32_t>(RemovableFeature::IntlOther) ? "IntlOther"_s : record.feature == static_cast<uint32_t>(RemovableFeature::IntlCollation) ? "IntlCollation"_s : record.feature == static_cast<uint32_t>(RemovableFeature::Interpreter) ? "Interpreter"_s : ASCIILiteral();
            if (record.builtin == Wire::none || feature.isNull())
                continue;
            StringPrintStream builtin;
            IRPrinter(builtin, stages.program()).print(BuiltinID(record.builtin));
            if (builtin.toString().startsWith(subject))
                out.println(feature, " by "_s, builtin.toString());
        }
    });
    return out.toString();
}

// v2 is the class.
#define AOT_STREAM(name) \
    "    v1 = PropGet v0 key=\"" name "\" [isFreeName]\n" \
    "    v2 = Convert v1 declared={type=builtin(" name ") flags=[IsExpected]}\n"

// v5 is what a function of Bun answers.
#define AOT_CALL_OF_BUN(member, token) \
    "    v1 = PropGet v0 key=\"Bun\" [isFreeName]\n" \
    "    v2 = Convert v1 declared={type=builtin(Bun) flags=[IsExpected]}\n" \
    "    v3 = PropGet v2 key=\"" member "\"\n" \
    "    v4 = Convert v3 declared={type=builtin(" token ") flags=[IsExpected]}\n" \
    "    v5 = Call v4, v2 calleeKey=\"" member "\" calleeName=\"Bun." member "\"\n"

static String usesOfStreamIn(ASCIILiteral statements)
{
    return usesOf("DecompressionStream"_s, statements);
}

static constexpr ASCIILiteral usesOfEveryStream = "IntlOther by DecompressionStream\nIntlOther by DecompressionStreamPrototype\n"_s;
static constexpr ASCIILiteral usesOfStreamOfBrotli = "IntlCollation by DecompressionStream\nIntlOther by DecompressionStream\nIntlOther by DecompressionStreamPrototype\n"_s;

// new DecompressionStream("gzip")
static void testConstructionWithAnotherTextLeavesFeatureOut()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = String string=\"gzip\"\n    v4 = Construct v2, -, v3 calleeName=\"DecompressionStream\"\n"_s) == usesOfEveryStream);
}

// new DecompressionStream("brotli")
static void testConstructionWithTheTextKeepsFeature()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = String string=\"brotli\"\n    v4 = Construct v2, -, v3 calleeName=\"DecompressionStream\"\n"_s) == usesOfStreamOfBrotli);
}

// new DecompressionStream("gzip", "brotli") and new DecompressionStream("brotli", "gzip"): the condition names the first operand.
static void testConstructionAsksTheOperandThatTheConditionNames()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = String string=\"gzip\"\n    v4 = String string=\"brotli\"\n    v5 = Construct v2, -, v3, v4 calleeName=\"DecompressionStream\"\n"_s) == usesOfEveryStream);
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = String string=\"brotli\"\n    v4 = String string=\"gzip\"\n    v5 = Construct v2, -, v3, v4 calleeName=\"DecompressionStream\"\n"_s) == usesOfStreamOfBrotli);
}

// new DecompressionStream(globalThis.format)
static void testConstructionWithTextNobodyKnowsKeepsFeature()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = PropGet v0 key=\"format\"\n    v4 = Construct v2, -, v3 calleeName=\"DecompressionStream\"\n"_s) == usesOfStreamOfBrotli);
}

// new DecompressionStream(...["gzip"]): a list is no operand that the site spells out.
static void testConstructionWithListKeepsFeature()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = String string=\"gzip\"\n    v4 = NewArray v3\n    v5 = ConstructList v2, -, v4 calleeName=\"DecompressionStream\"\n"_s) == usesOfStreamOfBrotli);
}

// globalThis.Stream = DecompressionStream; new DecompressionStream("gzip")
static void testConstructorThatIsLetGoKeepsFeature()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    PropSet v0, v2 key=\"Stream\"\n    v4 = String string=\"gzip\"\n    v5 = Construct v2, -, v4 calleeName=\"DecompressionStream\"\n"_s) == usesOfStreamOfBrotli);
}

// new DecompressionStream(): no operand can meet the condition, and the prototype object uses nothing that hangs on one.
static void testConstructionWithoutOperandLeavesFeatureOut()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = Construct v2 calleeName=\"DecompressionStream\"\n"_s) == usesOfEveryStream);
}

// globalThis.kept = DecompressionStream.prototype: whoever holds the prototype object reads the constructor off it, and hands it any text.
static void testPrototypeObjectThatIsLetGoKeepsFeatureByConstructor()
{
    AOT_TEST_CHECK(usesOfStreamIn(AOT_STREAM("DecompressionStream") "    v3 = PropGet v2 key=\"prototype\"\n    PropSet v0, v3 key=\"kept\"\n"_s) == usesOfStreamOfBrotli);
}

// An instance that the host hands out was made without a call of the constructor, and nobody was asked for the text. The table says of each of these
// classes that it has such an instance, so the condition holds for the class wherever an instance is in reach.

// Bun.streamOfResult(): the function answers with an instance.
static void testInstanceThatFunctionAnswersWithKeepsFeature()
{
    AOT_TEST_CHECK(usesOf("StreamOfResult"_s, AOT_CALL_OF_BUN("streamOfResult", "BunStreamOfResult") ""_s).contains("IntlCollation by StreamOfResult\n"_s));
    AOT_TEST_CHECK(usesOf("StreamOfResult"_s, AOT_STREAM("StreamOfResult") "    v3 = String string=\"gzip\"\n    v4 = Construct v2, -, v3 calleeName=\"StreamOfResult\"\n"_s).contains("IntlCollation by StreamOfResult\n"_s));
}

// Bun.holderOfStream(): the instance is in a field of what the function answers with.
static void testInstanceInFieldOfResultKeepsFeature()
{
    AOT_TEST_CHECK(usesOf("StreamInField"_s, AOT_CALL_OF_BUN("holderOfStream", "BunHolderOfStream") "    v6 = PropGet v5 key=\"stream\"\n"_s).contains("IntlCollation by StreamInField\n"_s));
}

// Bun.streamInProperty(): the instance is under a name of what the function answers with.
static void testInstanceInPropertyOfResultKeepsFeature()
{
    AOT_TEST_CHECK(usesOf("StreamInProperty"_s, AOT_CALL_OF_BUN("streamInProperty", "BunStreamInProperty") "    v6 = PropGet v5 key=\"stream\"\n"_s).contains("IntlCollation by StreamInProperty\n"_s));
}

// Bun.streamOfEntry.read(): the instance is an entry of the table.
static void testInstanceThatIsEntryKeepsFeature()
{
    String uses = usesOf("StreamOfEntry"_s,
        "    v1 = PropGet v0 key=\"Bun\" [isFreeName]\n"
        "    v2 = Convert v1 declared={type=builtin(Bun) flags=[IsExpected]}\n"
        "    v3 = PropGet v2 key=\"streamOfEntry\"\n"
        "    v4 = Convert v3 declared={type=builtin(BunStreamOfEntry) flags=[IsExpected]}\n"
        "    v5 = PropGet v4 key=\"read\"\n"
        "    v6 = Call v5, v4 calleeKey=\"read\"\n"_s);
    AOT_TEST_CHECK(uses.contains("IntlCollation by StreamOfEntry\n"_s));
}

// Bun.streamOfNamingMaker(): the function lists the feature itself, so the class is asked as if its constructor alone made instances.
static void testMakerThatListsFeatureLeavesClassAsItIs()
{
    String made = usesOf(""_s, AOT_CALL_OF_BUN("streamOfNamingMaker", "BunStreamOfNamingMaker") ""_s);
    AOT_TEST_CHECK(made.contains("IntlCollation by BunStreamOfNamingMaker\n"_s) && !made.contains("IntlCollation by StreamOfNamingMaker"_s));
    AOT_TEST_CHECK(!usesOf(""_s, AOT_STREAM("StreamOfNamingMaker") "    v3 = String string=\"gzip\"\n    v4 = Construct v2, -, v3 calleeName=\"StreamOfNamingMaker\"\n"_s).contains("IntlCollation"_s));
}

// new StreamWithCopy("gzip").copy(): a method needs an instance to make another. The feature that the constructor uses where the build admits code of the run
// hangs on no operand, and the prototype object uses it as before.
static void testMethodThatMakesAnInstanceOfItsClassLeavesFeatureOut()
{
    String uses = usesOf("StreamWithCopy"_s, AOT_STREAM("StreamWithCopy")
        "    v3 = String string=\"gzip\"\n"
        "    v4 = Construct v2, -, v3 calleeName=\"StreamWithCopy\"\n"
        "    v5 = PropGet v4 key=\"copy\"\n"
        "    v6 = Call v5, v4 calleeKey=\"copy\"\n"_s);
    AOT_TEST_CHECK(uses == "Interpreter by StreamWithCopyPrototype\nIntlOther by StreamWithCopy\nIntlOther by StreamWithCopyPrototype\n"_s);
}

// StreamWithCopy.supports("gzip"): a function on the class is no call of the constructor, and uses what the class may use.
static void testFunctionOnClassUsesWhatHangsOnOperandOfConstructor()
{
    String uses = usesOf("StreamWithCopy"_s, AOT_STREAM("StreamWithCopy")
        "    v3 = PropGet v2 key=\"supports\"\n"
        "    v4 = Convert v3 declared={type=builtin(StreamWithCopySupports) flags=[IsExpected]}\n"
        "    v5 = String string=\"gzip\"\n"
        "    v6 = Call v4, v2, v5 calleeKey=\"supports\" calleeName=\"StreamWithCopy.supports\"\n"_s);
    AOT_TEST_CHECK(uses.contains("IntlCollation by StreamWithCopySupports\n"_s) && !uses.contains("IntlCollation by StreamWithCopy\n"_s));
}

static std::span<const NativeTest> featuresOfConstructionTests()
{
    static constexpr NativeTest tests[] {
        { "stand-in-host/a-construction-with-another-text-leaves-out-the-feature-that-hangs-on-the-text"_s, testConstructionWithAnotherTextLeavesFeatureOut },
        { "stand-in-host/a-construction-with-the-text-keeps-the-feature-that-hangs-on-it"_s, testConstructionWithTheTextKeepsFeature },
        { "stand-in-host/a-construction-asks-the-operand-that-the-condition-names"_s, testConstructionAsksTheOperandThatTheConditionNames },
        { "stand-in-host/a-construction-with-a-text-nobody-knows-keeps-the-feature"_s, testConstructionWithTextNobodyKnowsKeepsFeature },
        { "stand-in-host/a-construction-with-a-list-keeps-the-feature"_s, testConstructionWithListKeepsFeature },
        { "stand-in-host/a-constructor-that-is-let-go-keeps-the-feature"_s, testConstructorThatIsLetGoKeepsFeature },
        { "stand-in-host/a-construction-without-the-operand-leaves-the-feature-out"_s, testConstructionWithoutOperandLeavesFeatureOut },
        { "stand-in-host/a-prototype-object-that-is-let-go-keeps-the-feature-by-the-constructor"_s, testPrototypeObjectThatIsLetGoKeepsFeatureByConstructor },
        { "stand-in-host/an-instance-that-a-function-answers-with-keeps-the-feature"_s, testInstanceThatFunctionAnswersWithKeepsFeature },
        { "stand-in-host/an-instance-in-a-field-of-a-result-keeps-the-feature"_s, testInstanceInFieldOfResultKeepsFeature },
        { "stand-in-host/an-instance-in-a-property-of-a-result-keeps-the-feature"_s, testInstanceInPropertyOfResultKeepsFeature },
        { "stand-in-host/an-instance-that-is-an-entry-keeps-the-feature"_s, testInstanceThatIsEntryKeepsFeature },
        { "stand-in-host/a-maker-that-lists-the-feature-leaves-the-class-as-it-is"_s, testMakerThatListsFeatureLeavesClassAsItIs },
        { "stand-in-host/a-method-that-makes-an-instance-of-its-class-leaves-the-feature-out"_s, testMethodThatMakesAnInstanceOfItsClassLeavesFeatureOut },
        { "stand-in-host/a-function-on-a-class-uses-what-hangs-on-an-operand-of-the-constructor"_s, testFunctionOnClassUsesWhatHangsOnOperandOfConstructor },
    };
    return tests;
}

#undef AOT_STREAM
#undef AOT_CALL_OF_BUN

std::span<const NativeTestProvider> nativeTestProvidersOfHost()
{
    static constexpr NativeTestProvider providers[] { featuresOfConstructionTests };
    return providers;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
