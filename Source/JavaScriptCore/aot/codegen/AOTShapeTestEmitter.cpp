/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTShapeTestEmitter.h"

#if ENABLE(AOT)

#include "AOTCellFormat.h"
#include "AOTCompileUnit.h"
#include "AOTEffectsNet.h"
#include "AOTInstance.h"
#include "AOTLayoutData.h"
#include "AOTShapeTest.h"
#include "AOTSort.h"
#include "AOTTypeArena.h"
#include "AOTTypeTestPlan.h"
#include "MarkedBlock.h"
#include <algorithm>

namespace JSC { namespace AOT { namespace Typed {

static_assert(offsetOfShapeWord + sizeof(uint32_t) <= MarkedBlock::atomSize);
static_assert(offsetOfOrderWord + sizeof(uint32_t) <= MarkedBlock::atomSize);
static_assert(immediateBitsWindow <= 64);

ShapeTestEmitter::ShapeTestEmitter(CodeGenerator& generator)
    : OperationEmitter(generator)
{
}

TypeReader ShapeTestEmitter::typeReader() const
{
    return m_generator.inputs().types;
}

Word32 ShapeTestEmitter::shapeWordOf(CellPointer cell)
{
    return bitOr(loadField<Word32>(cell, m_heaps.AOTObject_shapeNumber), word32(static_cast<int32_t>(shapeWordIsUnmarked)));
}

Word32 ShapeTestEmitter::shapeWordOf(CellPointer cell, LayoutSetID possible)
{
    if (includesSlimLayout(possible))
        return shapeWordOfCellThatMayBeSlim(cell, !mayBearMark(possible));
    return mayBearMark(possible) ? shapeWordOf(cell) : shapeWordWithMarkOf(cell);
}

bool ShapeTestEmitter::includesSlimLayout(LayoutSetID layouts) const
{
    return m_plan.slots().hasSlimLayouts() && layouts && m_plan.slots().someIsSlim(membersOf(typeReader(), layouts));
}

Word32 ShapeTestEmitter::shapeWordOfCellThatMayBeSlim(CellPointer cell, bool keepsMark, std::optional<Word32> structureID)
{
    Word32 word = keepsMark ? shapeWordWithMarkOf(cell) : shapeWordOf(cell);
    // A cell does not become or cease to be a slim object, and all of its Structures have one layout.
    Machine::DeclaredAccessesSuspension suspension(m_out);
    return selectByBranch<Word32>(hasBits(word, bitThatSlimObjectsLack), [&] { return word; }, [&] {
        return selectByBranch<Word32>(hasMutableCellType(cell, CompiledObjectType), [&] {
            Pointer layout = loadField<Pointer>(structureID ? decodeStructureID(*structureID) : loadStructure(cell), m_heaps.AOTCompiledStructure_layout);
            return sub(word32(0), Word32(m_out.load32(m_out.address(m_heaps.AOTImage_tables, layout.value(), OBJECT_OFFSETOF(LayoutData, shape)))));
        }, [&] { return word; });
    });
}

// Applies `ofShapeWord` to the shape word. Nearly all objects of a slim layout have its usual Structure, which is quicker to ask for.
template<typename T>
T ShapeTestEmitter::askCellThatMayBeSlim(CellPointer cell, LayoutSetID tested, bool keepsMark, NOESCAPE const auto& ofShapeWord)
{
    std::span<const LayoutID> members = membersOf(typeReader(), tested);
    ShapeRange shapes = m_plan.shapes().shapesOf(members[0]);
    if (members.size() != 1 || shapes.count != 1)
        return ofShapeWord(shapeWordOfCellThatMayBeSlim(cell, keepsMark));

    Machine::DeclaredAccessesSuspension suspension(m_out);
    Join<T> result(m_out);
    LBasicBlock hasOtherStructure = newBlock();
    Word32 structureID = loadStructureID(cell);
    // Like a site's cache, an entry is cleared when its Structure dies. No cell has the ID zero.
    Pointer table = loadImmutablePointer(AOT_INSTANCE_OFFSET(objects.usualStructureIDs));
    Word32 usual(m_out.load32(m_out.address(m_heaps.AOTInstance_siteCaches, table.value(), shapes.first * sizeof(uint32_t))));
    branchUnless(equal(structureID, usual), hasOtherStructure);
    result.add(ofShapeWord(word32(static_cast<int32_t>(AOT::shapeWordOf(shapes.first)))));

    m_out.appendTo(hasOtherStructure);
    result.add(ofShapeWord(shapeWordOfCellThatMayBeSlim(cell, keepsMark, structureID)));
    return result.finish();
}

Condition ShapeTestEmitter::isShapeWord(Word32 word)
{
    if (m_plan.slots().hasSlimLayouts())
        return aboveOrEqual(word, word32(static_cast<int32_t>(compiledObjectShapeBit | bitThatSlimObjectsLack)));
    return hasBits(word, compiledObjectShapeBit);
}

Condition ShapeTestEmitter::isNoTopByteOfShapeWord(Word32 byte)
{
    if (m_plan.slots().hasSlimLayouts())
        return notEqual(byte, UINT8_MAX);
    return hasNoBits(byte, compiledObjectShapeBit >> 24);
}

bool ShapeTestEmitter::mayBearMark(LayoutSetID layouts)
{
    if (!layouts)
        return true;
    return (liesInThread(layouts) ? m_setsThatMayBearMark : testsKeptAcrossUnits().setsThatMayBearMark).ensure(layouts, [&] {
        return std::ranges::any_of(membersOf(typeReader(), layouts), [&](LayoutID member) {
            return m_plan.layout(member).mayBearMark;
        });
    }).iterator->value;
}

ShapeTestEmitter::IndexByShape ShapeTestEmitter::indexByShapeOf(CellPointer cell, LayoutSetID possible)
{
    if (includesSlimLayout(possible))
        return { signExtended(shapeWordOfCellThatMayBeSlim(cell, false)), 0 };
    if (isX86_64() && m_plan.shapes().numberOfShapes() <= 1u << 16)
        return { zeroExtended(Word32(m_out.load16ZeroExt32(m_out.address(m_heaps.AOTObject_shapeNumber, cell.value(), offsetOfShapeWord)))), -static_cast<int32_t>(sizeof(uint32_t) << 16) };
    return { signExtended(shapeWordOf(cell)), 0 };
}

bool ShapeTestEmitter::paysForMark(LayoutSetID tested, const Type& known)
{
    return mayBearMark(tested) && (!known.hasOnlyLayouts() || known.traitsOfNamed.contains(ObjectTrait::MayHaveLayoutBelow));
}

Word32 ShapeTestEmitter::shapeWordWithMarkOf(CellPointer cell)
{
    return loadField<Word32>(cell, m_wordIsAskedForMark ? m_heaps.AOTObject_shapeWord : m_heaps.AOTObject_shapeNumber);
}

Condition ShapeTestEmitter::bearsMark(CellPointer cell)
{
    if (m_plan.slots().hasSlimLayouts())
        return equal(bitAnd(loadField<Word32>(cell, m_heaps.AOTObject_shapeWord), word32(bitThatSlimObjectsLack | shapeWordIsUnmarked)), word32(bitThatSlimObjectsLack));
    return hasNoBits(Word32(m_out.load8ZeroExt32(m_out.address(m_heaps.AOTObject_shapeWord, cell.value(), offsetOfByteWithMark))), byteWithMarkIsUnmarked);
}

Condition ShapeTestEmitter::bearsNoMark(CellPointer cell)
{
    if (m_plan.slots().hasSlimLayouts())
        return logicalNot(bearsMark(cell));
    return hasBits(Word32(m_out.load8ZeroExt32(m_out.address(m_heaps.AOTObject_shapeWord, cell.value(), offsetOfByteWithMark))), byteWithMarkIsUnmarked);
}

void ShapeTestEmitter::setMark(CellPointer cell)
{
    CodeGenerator::InitializationScope scope(generator(), CodeGenerator::FillsCellOfHeap::No);
    storeField(cell, m_heaps.AOTObject_shapeWord, bitAnd(loadField<Word32>(cell, m_heaps.AOTObject_shapeWord), word32(static_cast<int32_t>(~shapeWordIsUnmarked))));
}

void ShapeTestEmitter::clearMark(CellPointer cell)
{
    CodeGenerator::InitializationScope scope(generator(), CodeGenerator::FillsCellOfHeap::No);
    storeField(cell, m_heaps.AOTObject_shapeWord, bitOr(loadField<Word32>(cell, m_heaps.AOTObject_shapeWord), word32(static_cast<int32_t>(shapeWordIsUnmarked))));
}

Word32 ShapeTestEmitter::orderWordOf(CellPointer cell, LayoutSetID possible)
{
    if (!includesSlimLayout(possible))
        return orderWordOfAnyCell(cell);
    std::span<const LayoutID> members = membersOf(typeReader(), possible);
    if (members.size() == 1)
        return word32(AOT::orderWordOf(0, m_plan.layout(members[0]).numberOfRecordFields));
    Condition hasWords = hasBits(loadField<Word32>(cell, m_heaps.AOTObject_shapeNumber), bitThatSlimObjectsLack);
    return selectByBranch<Word32>(hasWords, [&] { return orderWordOfAnyCell(cell); }, [&] { return word32(outOfLineOrderWord); });
}

Word32 ShapeTestEmitter::orderWordOfAnyCell(CellPointer cell)
{
    return loadField<Word32>(cell, m_heaps.AOTObject_orderWord);
}

bool ShapeTestEmitter::hasOnlyCompiledObjects(const Type& known) const
{
    return holdsOnlyCompiledObjects(typeReader(), m_plan, known);
}

bool ShapeTestEmitter::mayBeOtherThanCompiledObject(const Type& type) const
{
    return !hasOnlyCompiledObjects(type);
}

Condition ShapeTestEmitter::isCompiledObject(CellPointer cell)
{
    return isShapeWord(shapeWordWithMarkOf(cell));
}

ShapeTest ShapeTestEmitter::testOf(LayoutSetID tested) const
{
    if (tested && tested == m_setTestedLast)
        return m_testOfSetTestedLast;
    ShapeTest test = m_plan.shapes().testOf(tested, membersOf(typeReader(), tested));
    RELEASE_ASSERT(holdsForAnyCell(test.form));
    m_setTestedLast = tested;
    m_testOfSetTestedLast = test;
    return test;
}

ShapeTestsKeptAcrossUnits& ShapeTestEmitter::testsKeptAcrossUnits()
{
    if (!m_testsKeptAcrossUnits) {
        m_testsKeptAcrossUnits = &generator().procedure().arena().objectKeptAcrossResets<ShapeTestsKeptAcrossUnits>();
        bool isOfAnotherTable = m_testsKeptAcrossUnits->table != &m_plan.shapes();
        if (isOfAnotherTable) {
            m_testsKeptAcrossUnits->entries.fill(ShapeTestsKeptAcrossUnits::Entry { });
            m_testsKeptAcrossUnits->setsThatMayBearMark.clear();
            m_testsKeptAcrossUnits->table = &m_plan.shapes();
        }
        if (isOfAnotherTable || liesInThread(m_testsKeptAcrossUnits->setListedLast)) {
            m_testsKeptAcrossUnits->setListedLast = { };
            m_testsKeptAcrossUnits->shapesOfSetListedLast.shrink(0);
        }
    }
    return *m_testsKeptAcrossUnits;
}

ShapeTestsKeptAcrossUnits::Entry& ShapeTestEmitter::entryKeptAcrossUnits(uint64_t testedAndKnown)
{
    return testsKeptAcrossUnits().entries[(testedAndKnown * 0x9E3779B97F4A7C15ull) >> (64 - ShapeTestsKeptAcrossUnits::numberOfBits)];
}

std::span<const uint32_t> ShapeTestEmitter::shapesOf(LayoutSetID set)
{
    ShapeTestsKeptAcrossUnits& kept = testsKeptAcrossUnits();
    if (kept.setListedLast != set) {
        kept.setListedLast = set;
        kept.shapesOfSetListedLast.shrink(0);
        m_plan.shapes().appendMemberShapes(membersOf(typeReader(), set), kept.shapesOfSetListedLast);
    }
    return kept.shapesOfSetListedLast.span();
}

Condition ShapeTestEmitter::hasShapeIn(CellPointer cell, LayoutSetID tested, const Type& known, MarkedObjects marked)
{
    SetForScope wordIsAskedForMark(m_wordIsAskedForMark, marked != MarkedObjects::Pass && mayBearMark(tested));
    m_lastTestRejectsMarks = marked != MarkedObjects::Pass && marked != MarkedObjects::PassAlone;
    m_lastTestIsHeldAgainstEveryShape = true;
    bool shouldIgnoreMark = AOT::hasFlag(build().options().testing, Wire::TestingSwitch::IgnoreMarksInShapeChecks);
    WordOfTest word = (m_lastTestRejectsMarks && !shouldIgnoreMark) || !mayBearMark(tested) ? WordOfTest::AsItLies : WordOfTest::WithoutMark;
    if (isX86_64() && marked == MarkedObjects::PassAlone && word == WordOfTest::WithoutMark && !shouldIgnoreMark)
        word = WordOfTest::WithMark;
    if (marked == MarkedObjects::AreRefused || marked == MarkedObjects::AreAskedAgain || marked == MarkedObjects::PassAlone || !known.hasOnlyLayouts() || known.traitsOfNamed.contains(ObjectTrait::MayHaveLayoutBelow) || (includesSlimLayout(known.layouts) && known.layouts != tested))
        return passes(cell, tested, testOf(tested), word);
    const ShapeTable& shapes = m_plan.shapes();
    if (m_setKnownLast != known.layouts) {
        m_setKnownLast = known.layouts;
        m_setKnownLastHoldsCompiledObjectsAlone = hasOnlyCompiledObjects(known);
    }
    if (!m_setKnownLastHoldsCompiledObjectsAlone)
        return passes(cell, tested, testOf(tested), word);

    m_lastTestRejectsMarks = false;
    m_lastTestIsHeldAgainstEveryShape = false;
    if (includesSlimLayout(known.layouts))
        return boolean(true);
    if (uint32_t word = build().options().understatedEffects) [[unlikely]] {
        UnderstatedEffects row = UnderstatedEffects::decode(word);
        if (row.part == PartOfEffects::ShapesKnown && generator().unit().function.index() == row.row) {
            ShapeTable::ShapeList testedShapes;
            ShapeTable::ShapeList knownShapes;
            shapes.appendMemberShapes(membersOf(typeReader(), tested), testedShapes);
            shapes.appendMemberShapes(membersOf(typeReader(), known), knownShapes);
            knownShapes.removeLast();
            ShapeTest test = shapes.testOfShapes(testedShapes.span(), knownShapes.span());
            if (test.form == ShapeTestForm::BitSet) {
                if (std::optional<Condition> passesTest = passesBitSetThatHoldsEveryKnownShape(shapeWordOf(cell, known.layouts), tested, LayoutSetID(), testedShapes.span(), knownShapes.span()))
                    return *passesTest;
            }
            return passes(cell, tested, test, mayBearMark(known.layouts) ? WordOfTest::WithoutMark : WordOfTest::AsItLies);
        }
    }
    uint64_t testedAndKnown = static_cast<uint64_t>(tested.bits()) << 32 | known.layouts.bits();
    if (tested) {
        if (auto remembered = m_testsAmongKnownShapes.find(testedAndKnown); remembered != m_testsAmongKnownShapes.end())
            return passes(cell, tested, remembered->value, mayBearMark(known.layouts) ? WordOfTest::WithoutMark : WordOfTest::AsItLies);
    }
    ShapeTestsKeptAcrossUnits::Entry* kept = tested && !liesInThread(tested) && !liesInThread(known.layouts) ? &entryKeptAcrossUnits(testedAndKnown) : nullptr;
    if (kept && kept->testedAndKnown == testedAndKnown)
        return passes(cell, tested, kept->test, mayBearMark(known.layouts) ? WordOfTest::WithoutMark : WordOfTest::AsItLies);
    ShapeTable::ShapeList testedShapes;
    shapes.appendMemberShapes(membersOf(typeReader(), tested), testedShapes);
    std::span<const uint32_t> knownShapes = shapesOf(known.layouts);
    ShapeTest test = shapes.testOfShapes(testedShapes.span(), knownShapes);

    if (test.form == ShapeTestForm::BitSet) {
        if (std::optional<Condition> passesTest = passesBitSetThatHoldsEveryKnownShape(shapeWordOf(cell, known.layouts), tested, known.layouts, testedShapes.span(), knownShapes))
            return *passesTest;
    } else if (kept)
        *kept = ShapeTestsKeptAcrossUnits::Entry { testedAndKnown, test };
    else if (tested)
        m_testsAmongKnownShapes.add(testedAndKnown, test);
    return passes(cell, tested, test, mayBearMark(known.layouts) ? WordOfTest::WithoutMark : WordOfTest::AsItLies);
}

Condition ShapeTestEmitter::isShapeOf(Word32 shapeWord, LayoutID layout)
{
    ShapeRange shapes = m_plan.shapes().shapesOf(layout);
    if (shapes.isEmpty())
        return boolean(false);
    return passesRange(shapeWord, ShapeTest { .form = ShapeTestForm::Range, .first = shapes.first, .count = shapes.count });
}

void ShapeTestEmitter::branchOnShapeIn(CellPointer cell, LayoutSetID tested, const Type& known, BranchTargets targets, MarkedObjects marked)
{
    if (marked == MarkedObjects::Pass && paysForMark(tested, known)) {
        LBasicBlock failsAsItLies = newBlock();
        branch(hasShapeIn(cell, tested, known, MarkedObjects::AreAskedAgain), { targets.taken, unlikelyEdge(failsAsItLies) });
        m_out.appendTo(failsAsItLies);
        marked = MarkedObjects::PassAlone;
    }
    branch(hasShapeIn(cell, tested, known, marked), targets);
}

Vector<ShapeTestEmitter::ShapesOfMember, 8> ShapeTestEmitter::shapesOfMembersOf(LayoutSetID layouts)
{
    Vector<ShapesOfMember, 8> listed;
    for (LayoutID member : membersOf(typeReader(), layouts)) {
        ShapesOfMember shapesOfMember { member, { } };
        m_plan.shapes().appendMemberShapes(std::span<const LayoutID>(&member, 1), shapesOfMember.shapes);
        listed.append(WTF::move(shapesOfMember));
    }
    return listed;
}

Word32 ShapeTestEmitter::distanceOfUnmarkedObjectFromShape(CellPointer cell, LayoutSetID tested, uint32_t shape)
{
    SetForScope wordIsAskedForMark(m_wordIsAskedForMark, mayBearMark(tested));
    m_lastTestRejectsMarks = true;
    bool shouldIgnoreMark = AOT::hasFlag(build().options().testing, Wire::TestingSwitch::IgnoreMarksInShapeChecks);
    if (includesSlimLayout(tested))
        return askCellThatMayBeSlim<Word32>(cell, tested, !shouldIgnoreMark, [&](Word32 shapeWord) { return add(shapeWord, shape); });
    return add(shouldIgnoreMark && mayBearMark(tested) ? shapeWordOf(cell) : shapeWordWithMarkOf(cell), shape);
}

void ShapeTestEmitter::branchOnShapeAmongReceivers(const ValueContext& access, CellPointer cell, LayoutSetID tested, BranchTargets targets)
{
    TypeID known = types().intersectionOf(typeIDOf(access->objectOperand()), types().forLayoutSet(access->receivers()));
    branchOnShapeIn(cell, tested, types().at(known), targets);
}

Condition ShapeTestEmitter::passes(CellPointer cell, LayoutSetID tested, const ShapeTest& test, WordOfTest word)
{
    if (includesSlimLayout(tested))
        return askCellThatMayBeSlim<Condition>(cell, tested, word == WordOfTest::AsItLies, [&](Word32 shapeWord) { return passes(shapeWord, tested, test); });
    switch (test.form) {
    case ShapeTestForm::NeverPasses:
        return boolean(false);
    case ShapeTestForm::AlwaysPasses:
        return boolean(true);
    case ShapeTestForm::Block:
    case ShapeTestForm::BlockOrEarlier:
        return passesBlockByte(cell, test, word);
    case ShapeTestForm::OneShape:
        if (word == WordOfTest::WithMark)
            return equal(shapeWordWithMarkOf(cell), word32(AOT::shapeWordOf(test.first) & ~shapeWordIsUnmarked));
        break;
    case ShapeTestForm::UpTo:
    case ShapeTestForm::From:
    case ShapeTestForm::Range:
    case ShapeTestForm::ImmediateBits:
    case ShapeTestForm::BitSet:
        break;
    }
    return passes(word == WordOfTest::AsItLies ? shapeWordWithMarkOf(cell) : shapeWordOf(cell), tested, test);
}

Condition ShapeTestEmitter::passes(Word32 shapeWord, LayoutSetID tested, const ShapeTest& test)
{
    switch (test.form) {
    case ShapeTestForm::NeverPasses:
        return boolean(false);
    case ShapeTestForm::AlwaysPasses:
        return boolean(true);
    case ShapeTestForm::OneShape:
        return equal(shapeWord, word32(AOT::shapeWordOf(test.first)));
    case ShapeTestForm::UpTo:
        return aboveOrEqual(shapeWord, word32(AOT::shapeWordOf(test.last())));
    case ShapeTestForm::From:
        return belowOrEqual(shapeWord, word32(AOT::shapeWordOf(test.first)));
    case ShapeTestForm::Range:
        return passesRange(shapeWord, test);
    case ShapeTestForm::ImmediateBits: {
        Word32 distanceFromLast = add(shapeWord, word32(test.last()));
        Word32 shiftedBits = test.count <= 32
            ? shiftRightUnsigned(word32(static_cast<uint32_t>(test.bits)), distanceFromLast)
            : low32(Integer(m_out.lShr(m_out.constInt64(static_cast<int64_t>(test.bits)), distanceFromLast.value())));
        Condition isInRange = passesRange(shapeWord, test);
        return logicalAnd(isInRange, hasBits(shiftedBits, 1));
    }
    case ShapeTestForm::BitSet:
        return passesBitSet(shapeWord, tested, test);
    case ShapeTestForm::Block:
    case ShapeTestForm::BlockOrEarlier:
        break;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

Condition ShapeTestEmitter::passesRange(Word32 shapeWord, const ShapeTest& test)
{
    return below(add(shapeWord, test.last()), test.count);
}

Condition ShapeTestEmitter::passesBlockByte(CellPointer cell, const ShapeTest& test, WordOfTest word)
{
    TypedPointer pointer = m_out.address(m_wordIsAskedForMark ? m_heaps.AOTObject_shapeWord : m_heaps.AOTObject_shapeNumber, cell.value(), offsetOfShapeWord + 1);
    uint16_t expectedHalfword = blockTestHalfword(test.blockByte);
    Word32 halfword(isX86_64() ? m_out.load16ZeroExt32(pointer) : m_out.load16SignExt32(pointer));
    Word32 expected = word32(isX86_64() ? expectedHalfword : static_cast<int16_t>(expectedHalfword));
    if (word != WordOfTest::AsItLies) {
        constexpr uint16_t halfwordIsUnmarked = shapeWordIsUnmarked >> 8;
        halfword = bitOr(halfword, word32(isX86_64() ? halfwordIsUnmarked : static_cast<int16_t>(halfwordIsUnmarked)));
    }
    if (test.form == ShapeTestForm::Block)
        return equal(halfword, expected);
    RELEASE_ASSERT(test.form == ShapeTestForm::BlockOrEarlier);
    return aboveOrEqual(halfword, expected);
}

ShapeTestEmitter::BitSetConstant ShapeTestEmitter::bitSetConstant(LayoutSetID tested)
{
    return m_bitSetConstants.ensure(tested, [&] {
        EncodedShapeSet encoded = m_plan.shapes().encodedShapesOf(tested, membersOf(typeReader(), tested));
        return BitSetConstant { m_out.addConstantData(asBytes(encoded.words.span()), ConstantKind::ShapeSet), encoded.entries, encoded.words[0] };
    }).iterator->value;
}

Condition ShapeTestEmitter::passesBitSet(Word32 shapeWord, LayoutSetID tested, const ShapeTest& test)
{
    Word32 distanceFromLast = add(shapeWord, word32(test.last()));
    BitSetConstant constant = bitSetConstant(tested);
    Pointer words(m_out.relocatable(SymbolSpace::Constant, constant.index));
    auto addressOf = [&](Word32 element, unsigned logSize, ptrdiff_t offset = 0) {
        return m_out.address(m_heaps.AOTImage_tables, offsetBy(words, zeroExtended(element), logSize).value(), offset);
    };
    if (constant.entries == PagedBitSet::Entries::Hashed) {
        static_assert(sizeof(PagedBitSet::Slot) == sizeof(uint16_t));
        Word32 slot = shiftRightUnsigned(mul(distanceFromLast, word32(PagedBitSet::multiplierIn(constant.headOfHashedSet))), static_cast<int32_t>(PagedBitSet::shiftIn(constant.headOfHashedSet)));
        Word32 held(m_out.load16ZeroExt32(addressOf(slot, PagedBitSet::logBytesPerSlot, PagedBitSet::offsetOfSlots)));
        return equal(held, distanceFromLast);
    }
    Word32 index = select(below(distanceFromLast, test.count), distanceFromLast, test.count);
    if (constant.entries == PagedBitSet::Entries::None) {
        constexpr unsigned logBitsPerHalf = PagedBitSet::logBitsPerPage - 1;
        constexpr unsigned logBytesPerHalf = PagedBitSet::logBytesPerWord - 1;
        Word32 half(m_out.load32(addressOf(shiftRightUnsigned(index, word32(logBitsPerHalf)), logBytesPerHalf)));
        return hasBits(shiftRightUnsigned(half, index), 1);
    }
    Word32 page = shiftRightUnsigned(index, word32(PagedBitSet::logBitsPerPage));
    Word32 word(constant.entries == PagedBitSet::Entries::Wide ? m_out.load16ZeroExt32(addressOf(page, PagedBitSet::logBytesPerWideEntry)) : m_out.load8ZeroExt32(addressOf(page, PagedBitSet::logBytesPerNarrowEntry)));
    Integer bits(m_out.load64(addressOf(word, PagedBitSet::logBytesPerWord)));
    return hasBits(Integer(m_out.lShr(bits.value(), index.value())), 1);
}

std::optional<Condition> ShapeTestEmitter::passesBitSetThatHoldsEveryKnownShape(Word32 shapeWord, LayoutSetID tested, LayoutSetID known, std::span<const uint32_t> testedShapes, std::span<const uint32_t> knownShapes)
{
    constexpr uint32_t maxNumberOfBits = maxPagesInShortShapeSet * PagedBitSet::bitsPerPage;
    constexpr unsigned logBitsPerHalf = PagedBitSet::logBitsPerPage - 1;
    constexpr unsigned logBytesPerHalf = PagedBitSet::logBytesPerWord - 1;

    uint32_t first = knownShapes.front();
    uint32_t last = knownShapes.back();
    if (last - first >= maxNumberOfBits)
        return std::nullopt;

    uint64_t key = static_cast<uint64_t>(tested.bits()) << 32 | known.bits();
    uint32_t constant = m_bitSetsThatHoldEveryKnownShape.ensure(key, [&] {
        Vector<uint32_t, 16> halves(FillWith { }, ((last - first + 1) >> logBitsPerHalf) + 1, 0u);
        for (uint32_t shape : testedShapes) {
            if (shape < first || shape > last)
                continue;
            uint32_t distanceFromLast = last - shape;
            halves[distanceFromLast >> logBitsPerHalf] |= 1u << (distanceFromLast & ((1u << logBitsPerHalf) - 1));
        }
        return m_out.addConstantData(asBytes(halves.span()), ConstantKind::ShapeBitmap);
    }).iterator->value;

    uint32_t count = last - first + 1;
    Word32 distanceFromLast = add(shapeWord, word32(last));
    Word32 index = select(below(distanceFromLast, count), distanceFromLast, count);
    Pointer halves(m_out.relocatable(SymbolSpace::Constant, constant));
    Pointer half = offsetBy(halves, zeroExtended(shiftRightUnsigned(index, word32(logBitsPerHalf))), logBytesPerHalf);
    Word32 bits(m_out.load32(m_out.address(m_heaps.AOTImage_tables, half.value())));
    return hasBits(shiftRightUnsigned(bits, index), 1);
}

void ShapeTestEmitter::switchOnShape(CellPointer cell, std::span<const LayoutSetID> cases, std::span<const BlockEdge> targets, BlockEdge otherwise)
{
    RELEASE_ASSERT(cases.size() == targets.size());
    Vector<ShapeTest, 8> tests;
    tests.reserveInitialCapacity(cases.size());
    for (LayoutSetID layouts : cases)
        tests.append(testOf(layouts));
    bool someCaseMayBearMark = std::ranges::any_of(cases, [&](LayoutSetID layouts) {
        return mayBearMark(layouts);
    });
    bool hasAtMostOneShapePerCase = std::ranges::all_of(tests, [](const ShapeTest& test) {
        return test.form == ShapeTestForm::OneShape || test.form == ShapeTestForm::NeverPasses;
    });

    if (hasAtMostOneShapePerCase) {
        Vector<SwitchTarget, 8> switchTargets;
        switchTargets.reserveInitialCapacity(cases.size());
        for (size_t index = 0; index < cases.size(); ++index) {
            if (tests[index].form == ShapeTestForm::OneShape)
                switchTargets.append(SwitchTarget { static_cast<int32_t>(AOT::shapeWordOf(tests[index].first)), targets[index] });
        }
        AOT::stableSort(switchTargets, { }, &SwitchTarget::caseValue);
        switchTargets.shrink(std::ranges::unique(switchTargets, { }, &SwitchTarget::caseValue).begin() - switchTargets.begin());
        if (switchTargets.isEmpty()) {
            m_out.jump(otherwise.block());
            return;
        }
        bool someCaseIsSlim = std::ranges::any_of(cases, [&](LayoutSetID layouts) { return includesSlimLayout(layouts); });
        Word32 shapeWord = someCaseIsSlim ? shapeWordOfCellThatMayBeSlim(cell, !someCaseMayBearMark) : someCaseMayBearMark ? shapeWordOf(cell) : shapeWordWithMarkOf(cell);
        m_out.switchOn(shapeWord.value(), switchTargets.span(), otherwise);
        return;
    }

    for (size_t index = 0; index < cases.size(); ++index) {
        bool isLast = index + 1 == cases.size();
        BlockEdge next = isLast ? otherwise : normalEdge(newBlock());
        branch(passes(cell, cases[index], tests[index], someCaseMayBearMark ? WordOfTest::WithoutMark : WordOfTest::AsItLies), { targets[index], next });
        if (!isLast)
            m_out.appendToContinuation(next.block());
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
