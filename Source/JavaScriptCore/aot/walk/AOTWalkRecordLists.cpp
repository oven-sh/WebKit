/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTWalkRecordLists.h"

#if ENABLE(AOT)

#include "AOTFacts.h"
#include "AOTIRProgram.h"
#include "AOTRecordLists.h"
#include "AOTTypeArena.h"
#include "AOTWalkKnown.h"
#include "AOTWalkNumberForms.h"
#include "AOTWalkNumberGuesses.h"

namespace JSC { namespace AOT { namespace Typed {

static bool canGuardRecords(Walker& walker)
{
    return walker.isInLoop() && walker.has(Mechanism::Guesses) && walker.opensGuesses() && walker.canRestartIteration() && walker.canBuildIterationGuard();
}

static bool guardForRecords(Walker& walker, Reference test, Origin origin)
{
    if (!test || !test.isValue())
        return false;
    if (std::optional<bool> outcome = outcomeKnownOf(walker, test))
        return *outcome;
    BlockID passed = walker.addBlock();
    BlockID failed = walker.addBlock(BlockFrequency::Rare);
    walker.letGuessFailUnasked(failed, origin);
    walker.branch(test, passed, failed, true);
    walker.continueIn(failed);
    if (!walker.isUnreachable())
        walker.restartIteration();
    walker.continueIn(passed);
    walker.recordSpeculation();
    return !walker.isUnreachable() && !walker.hasFailed();
}

static bool guardKeyOfRecord(Walker& walker, Reference key, Reference count, Origin origin)
{
    if (!key || !count || !count.isValue() || !walker.types().at(walker.typeOf(key)).isInteger() || walker.types().at(walker.typeOf(key)).integers.maximum < 0)
        return false;
    // Relations are numbered, so this finds the program's own test and the guard of the word before.
    if (walker.types().at(walker.typeOf(key)).integers.minimum < 0 && !guardForRecords(walker, buildIntegerOperator(walker, Opcode::GreaterEq, key, integerInNumberForms(walker, 0), origin), origin))
        return false;
    return guardForRecords(walker, buildIntegerOperator(walker, Opcode::Less, key, count, origin), origin);
}

static bool recordFieldIsLikelyInt32(Walker& walker, const BodyValue& decode)
{
    TypeID proven = walker.facts().linked().provenOfField({ decode.layout(), decode.field() });
    Type held = walker.types().at(proven ? proven : TypeID(TypeTable::anything));
    if (!(held.primitives & Primitive::Integer) || held.integers.minimum > Range::int32().maximum || isStoredAsDoubleInRecord(held) || !held.hasOnlyPrimitives(Primitive::Number | Primitive::Undefined | Primitive::Absent))
        return false;
    if (!(held.primitives & Primitive::FractionalNumber))
        return true;
    const BodyIndex& index = walker.currentBodyIndex();
    static constexpr OpcodeSet waysToKey { Opcode::Convert, Opcode::Add, Opcode::Sub };
    ValueID term = decode.id();
    ValueID user = index.onlyUsingValue(term);
    while (user && waysToKey.contains(index.opcodeOf(user)))
        user = index.onlyUsingValue(term = user);
    return user && (index.opcodeOf(user) == Opcode::ElemGet || index.opcodeOf(user) == Opcode::ElemSet) && index.value(user).propertyOperand() == term;
}

// The word itself if it is sure to stand for a field, and otherwise nothing.
static Reference wordOfPresentRecord(Walker& walker, Reference word, const BodyValue& decode)
{
    if (!word.isValue())
        return { };
    if (walker.code().at(word.id()).opcode == Opcode::EncodeRecordField)
        return word;
    word = walker.nameNarrowedBehindTests(word);
    TypeArena& types = walker.types();
    TypeID int32 = types.integer(Range::int32());
    if (types.isSubset(walker.typeOf(word), int32))
        return word;
    if (!canGuardRecords(walker) || !recordFieldIsLikelyInt32(walker, decode) || !types.isSubset(int32, walker.typeOf(word)))
        return { };
    Origin origin = walker.originOf(decode);
    Draft isInt32(Opcode::TypeTest, origin);
    walker.chooseConservativeFields(isInt32);
    isInt32.setValueOperand(word);
    isInt32.setTestedType(int32);
    isInt32.setMayRejectWholeDoubles(true);
    Reference test = walker.build(WTF::move(isInt32));
    return guardForRecords(walker, test, origin) ? buildProofOfNumber(walker, word, test, origin) : Reference();
}

static Reference answerOfRecordListOperation(Walker& walker, const BodyValue& value)
{
    const BodyIndex& index = walker.currentBodyIndex();
    const Code& code = walker.code();
    Opcode opcode = value.opcode();
    if (opcode == Opcode::RequireObjectCoercible) {
        ValueID user = index.onlyUsingValue(value.id());
        return user && index.opcodeOf(user) == Opcode::DecodeRecordField ? wordOfPresentRecord(walker, walker.referenceOf(value.operand(0)), index.value(user)) : Reference();
    }
    if (opcode == Opcode::DecodeRecordField) {
        Reference word = wordOfPresentRecord(walker, walker.referenceOf(value.operand(0)), value);
        if (!word || code.at(word.id()).opcode != Opcode::EncodeRecordField)
            return word;
        ValueID field = code.at(word.id()).operand(0);
        return code.isConstant(field) ? Reference::constant(field) : Reference::value(field);
    }
    if (!canGuardRecords(walker))
        return { };

    Origin origin = walker.originOf(value);
    Reference list = walker.referenceOf(value.listOperand());
    if (opcode == Opcode::GetRecordListLength) {
        Draft test(Opcode::HasRecordsInPlace, origin);
        test.setListOperand(list);
        return guardForRecords(walker, walker.build(WTF::move(test)), origin) ? walker.referenceOf(value.countOperand()) : Reference();
    }

    Reference key = value.propertyOperand() ? walker.referenceOf(value.propertyOperand()) : Reference();
    if (opcode == Opcode::GetRecordWord) {
        if (value.as<Opcode::GetRecordWord>().isKnownInside() || !guardKeyOfRecord(walker, key, walker.referenceOf(value.countOperand()), origin))
            return { };
        Draft read = walker.draftOf(value);
        read.setIsKnownInside(true);
        return walker.build(WTF::move(read));
    }

    Draft count(Opcode::CountRecords, origin);
    count.setListOperand(list);
    count.setRecordLayout(value.recordLayout());
    if (!guardKeyOfRecord(walker, key, walker.build(WTF::move(count)), origin))
        return { };
    Draft store = walker.draftOf(value);
    store.opcode = Opcode::OverwriteRecord;
    return walker.build(WTF::move(store));
}

bool buildRecordListOperation(Walker& walker, const BodyValue& value)
{
    if (!walker.currentBodyIndex().holdsAnyOf(opcodesOfFamily(OperationFamily::RecordList)))
        return false;
    Reference answer = answerOfRecordListOperation(walker, value);
    if (answer)
        walker.bind(value.id(), answer);
    return answer || walker.isUnreachable() || walker.hasFailed();
}

bool loopReadsRecords(Walker& walker, BlockID inputHead)
{
    const BodyIndex& index = walker.currentBodyIndex();
    LoopID loop = index.loopOf(inputHead);
    if (!index.holdsAnyOf(OpcodeSet { Opcode::DecodeRecordField }) || index.loop(loop).numberOfLoopsWithin != 1)
        return false;
    for (BlockID member : index.membersOf(loop)) {
        for (BodyValue value : index.block(member).values()) {
            if (value.opcode() == Opcode::DecodeRecordField ? recordFieldIsLikelyInt32(walker, value) : value.opcode() == Opcode::GetRecordWord && value.as<Opcode::GetRecordWord>().maySpill() && value.propertyOperand())
                return true;
        }
    }
    return false;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
