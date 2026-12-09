/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLayoutAdvice.h"

#if ENABLE(AOT)

#include "AOTBodyIndex.h"
#include "AOTCellFormat.h"
#include "AOTFacts.h"
#include "AOTLinkTables.h"
#include "AOTTypeArena.h"
#include "AOTUnitedFamilies.h"
#include <wtf/WeakRandom.h>
#include <wtf/text/StringHash.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace JSC { namespace AOT { namespace Typed {

static bool mayBeObservedForLayoutAdvice(const Layout& layout)
{
    return layout.kind == LayoutKind::Record || layout.kind == LayoutKind::Instance;
}

static Vector<ObservedLayout> makeUpObservedLayouts(const Program& program, const BitVector& keysWithNames, uint32_t seed)
{
    constexpr size_t numberOfOtherNames = 48;
    constexpr std::array values { ObservedValue::Reference, ObservedValue::Reference, ObservedValue::Int32, ObservedValue::Int32, ObservedValue::Boolean, ObservedValue::Other, ObservedValue::UndefinedOrNull };
    WeakRandom random(seed);
    uint32_t numberOfKeys = static_cast<uint32_t>(keysWithNames.bitCount());
    Vector<ObservedLayout> result;
    for (uint32_t index = 0; index < program.layouts.size(); ++index) {
        const Layout& layout = program.layouts[index];
        if (!mayBeObservedForLayoutAdvice(layout) || !random.getUint32(16))
            continue;
        ObservedLayout observed { LayoutID(index), random.getUint32(8) ? UINT32_MAX : 0, { } };
        observed.isExact = layout.kind == LayoutKind::Record && !layout.isDerived() && observed.mostSurvivors && random.getUint32(2);
        for (size_t number : keysWithNames) {
            PropertyKeyID key(static_cast<uint32_t>(number));
            if (!layout.findField(key) && random.getUint32(numberOfKeys) >= numberOfOtherNames)
                continue;
            // Mostly by name, or layouts that share a slot would seldom agree.
            uint32_t choice = random.getUint32(8) ? WTF::pairIntHash(seed, key.bits()) : random.getUint32();
            uint32_t share = random.getUint32(3) ? wholeObservedShare : 1;
            observed.names.append({ key, values[choice % values.size()], share, share });
            if (observed.isExact && observed.names.last().values == ObservedValue::Reference)
                observed.names.last().embeddedAs = key;
        }
        result.append(WTF::move(observed));
    }
    return result;
}

uint32_t fingerprintOfLayouts(const Program& program)
{
    uint32_t result = 0;
    Vector<char16_t> buffer;
    for (const Layout& layout : program.layouts) {
        result = WTF::pairIntHash(result, static_cast<uint32_t>(layout.kind) + 1);
        if (!mayBeObservedForLayoutAdvice(layout))
            continue;
        for (const Field& field : layout.fields) {
            if (!field.key || program.at(field.key).kind != PropertyKeyKind::Text)
                continue;
            for (char16_t character : program.strings.viewOf(program.at(field.key).text, buffer).codeUnits())
                result = result * 31 + character;
        }
    }
    return result;
}

static void addToObservedLayout(ObservedLayout& sum, const ObservedLayout& more)
{
    // What the program declares outranks a profile.
    if (sum.isExact && !more.isExact)
        return;
    if (more.isExact && !sum.isExact)
        sum = { more.layout, 0, { }, true, more.function, more.site };
    sum.layout = more.layout;
    sum.mostSurvivors = std::max(sum.mostSurvivors, more.mostSurvivors);
    for (const ObservedLayout::Name& name : more.names) {
        auto found = std::ranges::find(sum.names, name.key, &ObservedLayout::Name::key);
        if (found == sum.names.end()) {
            sum.names.append(name);
            continue;
        }
        found->values.add(name.values);
        found->embeddedAs = found->embeddedAs ? found->embeddedAs : name.embeddedAs;
        found->shareWithName = std::max(found->shareWithName, name.shareWithName);
        found->shareWithValue = std::max(found->shareWithValue, name.shareWithValue);
    }
}

static ObservedLayouts readLayoutProfiles(const Program& program, std::span<const uint8_t> orderFiles, uint32_t fingerprint)
{
    if (!hasLayoutProfile(orderFiles))
        return { };

    HashMap<String, PropertyKeyID> keys;
    BitVector keysWithNames;
    Vector<char16_t> buffer;
    for (uint32_t index = 0; program.types.hasStableNumber(PropertyKeyID(index)); ++index) {
        const PropertyKey& key = program.at(PropertyKeyID(index));
        if (StringView name = key.kind == PropertyKeyKind::Text ? program.strings.viewOf(key.text, buffer) : StringView(); isNameThatLayoutProfileHolds(name)) {
            keys.add(name.toString(), PropertyKeyID(index));
            keysWithNames.set(index);
        }
    }

    ObservedLayouts result;
    Vector<ObservedLayout>& listed = result.layouts;
    bool isInProfile = false;
    bool isInLayout = false;
    for (StringView line : StringView(byteCast<Latin1Character>(orderFiles)).split('\n')) {
        Vector<StringView, 5> words;
        for (StringView word : line.split(' '))
            words.append(word);
        auto isLine = [&](ASCIILiteral kind, size_t numberOfWords) {
            return words.size() == numberOfWords && words[0] == kind;
        };
        auto numberAt = [&](size_t index, uint32_t maximum = UINT32_MAX) {
            return std::min(parseInteger<uint32_t>(words[index]).value_or(maximum), maximum);
        };
        if (isLine("N"_s, 5)) {
            if (PropertyKeyID key = isInLayout ? keys.get(words[4].toString()) : PropertyKeyID())
                listed.last().names.append({ key, OptionSet<ObservedValue>::fromRaw(numberAt(1, INT8_MAX)), numberAt(2, wholeObservedShare), numberAt(3, wholeObservedShare) });
            continue;
        }
        // Later stages make layouts too.
        isInLayout = isInProfile && isLine("L"_s, 3) && numberAt(1) < program.layouts.size();
        if (isInLayout)
            listed.append({ LayoutID(numberAt(1)), numberAt(2), { } });
        else if (isLine("H"_s, 2)) {
            isInProfile = numberAt(1) == fingerprint;
            result.leftOutProfileOfOtherProgram |= !isInProfile;
        } else if (isLine("H"_s, 3) && words[1] == "random"_s)
            listed.appendVector(makeUpObservedLayouts(program, keysWithNames, numberAt(2)));
    }
    return result;
}

// The description has a letter for each key: r(eference), i(nt32), b(oolean), v(alue), or x for anything. Behind those keys comes
// the one that describes each value.
static ObservedLayout readDeclarationOfExactLayout(const Program& program, FunctionID function, const BodyValue& value)
{
    auto declaration = value.as<Opcode::DeclareExactLayout>();
    ObservedLayout result { declaration.layout(), UINT32_MAX, { }, true, function, value.id() };
    Vector<char16_t> buffer;
    StringView letters = program.strings.viewOf(declaration.description(), buffer);
    auto keys = declaration.declaredKeys();
    size_t nextValue = letters.length();
    for (size_t index = 0; index < keys.size() && index < letters.length(); ++index) {
        char16_t letter = letters[index];
        ObservedValue held = letter == 'r' || letter == 'v' ? ObservedValue::Reference : letter == 'i' ? ObservedValue::Int32 : letter == 'b' ? ObservedValue::Boolean : ObservedValue::Other;
        result.names.append({ keys[index], held, wholeObservedShare, wholeObservedShare });
        if (letter == 'v' && nextValue < keys.size())
            result.names.last().embeddedAs = keys[nextValue++];
    }
    return result;
}

ObservedLayouts readObservedLayouts(const Program& program, const BodyIndexTable& bodies, std::span<const uint8_t> orderFiles, uint32_t fingerprint)
{
    ObservedLayouts result = readLayoutProfiles(program, orderFiles, fingerprint);
    Vector<ObservedLayout> listed = std::exchange(result.layouts, { });
    for (uint32_t index = 0; index < program.functions.size(); ++index) {
        const BodyIndex* body = bodies.find(FunctionID(index));
        if (!body || !body->opcodes().contains(Opcode::DeclareExactLayout))
            continue;
        body->body().forEachBlock([&](BodyBlock block) {
            for (BodyValue value : block.values()) {
                if (value.opcode() == Opcode::DeclareExactLayout && program.at(value.as<Opcode::DeclareExactLayout>().layout()).kind == LayoutKind::Record)
                    listed.append(readDeclarationOfExactLayout(program, FunctionID(index), value));
            }
        });
    }
    if (listed.isEmpty())
        return result;

    result.layouts.grow(program.layouts.size());
    for (const ObservedLayout& observed : listed)
        addToObservedLayout(result.layouts[observed.layout.index()], observed);
    for (uint32_t index = 0; index < program.layouts.size(); ++index) {
        if (LayoutID declared = declaredLayoutOf(program, LayoutID(index)); declared.index() != index && result.layouts[declared.index()].isExact) {
            result.layouts[index] = result.layouts[declared.index()];
            result.layouts[index].layout = LayoutID(index);
        }
    }
    result.layouts.removeAllMatching([&](const ObservedLayout& observed) {
        return !observed.layout || !mayBeObservedForLayoutAdvice(program.at(observed.layout));
    });
    return result;
}

WTF::BitVector ObservedLayouts::keysOfEmbeddedValues() const
{
    WTF::BitVector keys;
    for (const ObservedLayout& observed : layouts) {
        for (const ObservedLayout::Name& name : observed.names) {
            if (name.embeddedAs)
                keys.set(name.key.index());
        }
    }
    return keys;
}

static constexpr OptionSet<ObservedValue> valuesOfEveryFormInLayoutAdvice { ObservedValue::UndefinedOrNull, ObservedValue::OutsideItsSlot };

static OptionSet<ObservedValue> valuesThatDecideFormInLayoutAdvice(OptionSet<ObservedValue> values)
{
    values.remove(valuesOfEveryFormInLayoutAdvice);
    return values ? values : ObservedValue::Reference;
}

static uint32_t widthOfSlotForLayoutAdvice(OptionSet<ObservedValue> values)
{
    values = valuesThatDecideFormInLayoutAdvice(values);
    if (values == ObservedValue::Boolean)
        return sizeof(uint8_t);
    return values == ObservedValue::Int32 || values == ObservedValue::Reference ? sizeof(uint32_t) : sizeof(uint64_t);
}

TypeID LayoutAdvice::typeOfSlotFor(TypeArena& types, OptionSet<ObservedValue> values)
{
    values = valuesThatDecideFormInLayoutAdvice(values);
    if (values == ObservedValue::Boolean)
        return TypeTable::boolean;
    if (values == ObservedValue::Int32)
        return TypeTable::int32;
    if (values == ObservedValue::Reference)
        return types.withPrimitives(TypeTable::object, (cellPrimitives & ~primitivesWithLists) | Primitive::UndefinedOrNull);
    return { };
}

static BitVector findLayoutsMadeByGeneratorsForAdvice(const Program& program, const BodyIndexTable& bodies)
{
    BitVector result;
    for (uint32_t index = 0; index < program.functions.size(); ++index) {
        const Function& function = program.at(FunctionID(index));
        const BodyIndex* body = function.has(FunctionFlags::IsGenerator) && !function.has(FunctionFlags::IsAsync) ? bodies.find(FunctionID(index)) : nullptr;
        if (!body)
            continue;
        body->body().forEachBlock([&](BodyBlock block) {
            for (BodyValue value : block.values()) {
                if (value.opcode() == Opcode::NewObject)
                    result.set(value.as<Opcode::NewObject>().layout().index());
            }
        });
    }
    return result;
}

LayoutAdvice::LayoutAdvice(const Program& program, const BodyIndexTable& bodies, const Families& families, const LinkTables& linked, const LinkTables& held)
{
    constexpr uint32_t fewestSurvivorsOfPackedLayout = 200;
    if (held.observed.layouts.isEmpty())
        return;

    // The layouts among which a name has one form, as in groupLayoutsForFields().
    uint32_t numberOfLayouts = static_cast<uint32_t>(program.layouts.size());
    UnitedFamilies groups(numberOfLayouts);
    BitVector layoutsInHierarchies;
    for (uint32_t index = 0; index < numberOfLayouts; ++index) {
        if (LayoutID base = mayBeObservedForLayoutAdvice(program.layouts[index]) ? writtenBaseOf(program.layouts[index]) : LayoutID()) {
            groups.unite(index, base.index());
            layoutsInHierarchies.set(index);
            layoutsInHierarchies.set(base.index());
        }
    }
    for (uint32_t number = 0; number < families.size(); ++number) {
        if (families.nearestFamilyAbove(FamilyID(number)))
            continue;
        LayoutID first;
        program.at(families.layoutsOf(FamilyID(number))).forEach([&](LayoutID member) {
            if (!first)
                first = member;
            groups.unite(first.index(), member.index());
        });
    }
    // The body that resumes a generator has only the straight form, which cannot make every layout (codegen/AOTStraightAllocations.cpp).
    BitVector layoutsWithoutAdvice = findLayoutsMadeByGeneratorsForAdvice(program, bodies);
    for (const ObservedLayout& observed : held.observed.layouts) {
        if (!observed.isExact || !layoutsWithoutAdvice.get(observed.layout.index()))
            continue;
        layoutsWithoutAdvice.clear(observed.layout.index());
        m_layoutsThatMayBeBornEmpty.set(observed.layout.index());
    }
    for (uint32_t index = 0; index < numberOfLayouts; ++index) {
        if (program.layouts[index].builtinLayout)
            layoutsWithoutAdvice.set(index);
    }
    m_groupOfLayout = Vector<uint32_t>(numberOfLayouts, [&](size_t index) {
        return layoutsWithoutAdvice.get(index) ? numberOfLayouts : groups.representativeOf(static_cast<uint32_t>(index));
    });

    Map<OptionSet<ObservedValue>> valuesByName;
    BitVector layoutsObserved;
    for (const ObservedLayout& observed : held.observed.layouts) {
        uint32_t index = observed.layout.index();
        layoutsObserved.set(index);
        if (observed.mostSurvivors >= fewestSurvivorsOfPackedLayout && (observed.isExact || linked.layout(observed.layout).isAllocated) && !layoutsWithoutAdvice.get(index)) {
            m_packedLayouts.set(index);
            m_exactLayouts.set(index, observed.isExact);
        }
        for (const ObservedLayout::Name& name : observed.names) {
            // The class that declares a field gives it its type in all below.
            for (LayoutID holder = observed.layout; holder && name.values - valuesOfEveryFormInLayoutAdvice; holder = writtenBaseOf(program.at(holder)))
                m_valuesByLayout.add(pairOf(holder.index(), name.key), name.values).iterator->value.add(name.values);
            valuesByName.add(name.key.bits(), OptionSet<ObservedValue> { }).iterator->value.add(name.values - ObservedValue::NotPlain - ObservedValue::OutsideItsSlot);
            if (!packs(observed.layout) || observed.isExact)
                continue;
            m_keysOfPackedLayouts.set(name.key.index());
            m_valuesByGroup.add(pairOf(m_groupOfLayout[index], name.key), ObservedValue::UndefinedOrNull).iterator->value.add(name.values);
        }
    }
    // Where the run stored nothing, what other objects hold under the name is the best guess.
    for (auto& [pair, values] : m_valuesByGroup) {
        if (!(values - valuesOfEveryFormInLayoutAdvice))
            values.add(valuesByName.get(static_cast<uint32_t>(pair)));
    }

    for (const ObservedLayout& observed : held.observed.layouts) {
        if (!packs(observed.layout))
            continue;
        place(program, linked, held, observed, layoutsInHierarchies.get(observed.layout.index()));
        for (uint32_t index = 0; index < numberOfLayouts && !observed.isExact; ++index) {
            if (m_groupOfLayout[index] == m_groupOfLayout[observed.layout.index()] && !layoutsObserved.get(index))
                placeLikeTwin(program, LayoutID(index), observed.layout);
        }
    }
}

// A field that a family shares leaves the cell in all of its members or in none, so another constructor of the same kind of object,
// which the run never called, would hold it back.
void LayoutAdvice::placeLikeTwin(const Program& program, LayoutID id, LayoutID packed)
{
    const Vector<Field>& fields = program.at(id).fields;
    bool isTwin = 2 * fields.size() >= program.at(packed).fields.size() && std::ranges::all_of(fields, [&](const Field& field) {
        return field.key && program.at(packed).findField(field.key);
    });
    if (!isTwin)
        return;
    for (const Field& field : fields) {
        if (placeOf(packed, field.key) == Place::OutOfLine)
            m_places.add(pairOf(id.index(), field.key), Place::OutOfLine);
    }
}

void LayoutAdvice::place(const Program& program, const LinkTables& linked, const LinkTables& held, const ObservedLayout& observed, bool listedFieldsStayInCell)
{
    struct Candidate {
        PropertyKeyID key;
        uint32_t width;
        uint32_t share;
        uint32_t claimToGranule;
        bool isNew;
    };
    const Layout& layout = program.at(observed.layout);
    bool gainsProperties = linked.layout(observed.layout).possibleChanges.contains(LayoutChange::GainsProperty);
    Vector<Candidate> candidates;
    uint64_t end = offsetOfFirstField + sizeof(uint32_t) + layout.fields.size() * sizeof(uint64_t);
    uint64_t shareOutside = 0;
    for (const ObservedLayout::Name& name : observed.names) {
        std::optional<uint32_t> field = layout.findField(name.key);
        bool isListed = !!field;
        bool isNew = !isListed && !std::ranges::contains(linked.appendedKeysOf(observed.layout), name.key) && !std::ranges::contains(held.appendedKeysOf(observed.layout), name.key);
        if (name.values.contains(ObservedValue::NotPlain) || (isNew && !(name.mayBeAppended && gainsProperties)))
            continue;
        uint32_t width = widthOfSlotForLayoutAdvice(valuesOf(observed.layout, name.key));
        if (isListed)
            end -= sizeof(uint64_t);
        if (isListed && listedFieldsStayInCell && !observed.isExact) {
            end += width;
            continue;
        }
        // Outside the cell undefined takes no room, unless an allocation is given it as a value that may be anything (needsStorageFor()).
        const LinkedCell* cell = isListed ? held.findCellOfField({ observed.layout, *field }) : nullptr;
        uint32_t share = cell && !cell->isLeftUndefinedByMakers && !cell->isGivenByNoMaker ? name.shareWithName : name.shareWithValue;
        candidates.append({ name.key, width, share, isListed ? UINT32_MAX : name.shareWithName, isNew });
        shareOutside += share;
    }
    std::ranges::stable_sort(candidates, [](const Candidate& a, const Candidate& b) {
        return a.share * b.width > b.share * a.width;
    });

    // An extension has a header and room to grow, and is slower to reach than the cell, so its bytes count for more.
    constexpr uint64_t costOfExtension = 16;
    constexpr uint64_t costOfValueInExtension = 12;
    constexpr size_t sizeStep = 16;
    size_t numberInCell = 0;
    uint64_t leastCost = UINT64_MAX;
    for (size_t count = 0;; ++count) {
        bool needsExtensionWord = count < candidates.size();
        uint64_t cost = WTF::roundUpToMultipleOf<sizeStep>(end + needsExtensionWord * sizeof(uint32_t)) * wholeObservedShare
            + std::min<uint64_t>(shareOutside, wholeObservedShare) * costOfExtension + shareOutside * costOfValueInExtension;
        if (cost <= leastCost || observed.isExact) {
            leastCost = cost;
            numberInCell = count;
        }
        if (!needsExtensionWord)
            break;
        end += candidates[count].width;
        shareOutside -= candidates[count].share;
    }

    // A name without a granule makes its object an object of extra properties, even if all it holds is undefined.
    std::ranges::stable_sort(candidates.mutableSpan().subspan(numberInCell), std::greater { }, &Candidate::claimToGranule);
    Vector<PropertyKeyID> keysToAppend;
    for (size_t index = 0; index < std::min<size_t>(candidates.size(), numberInCell + maxExtensionGranules); ++index) {
        const Candidate& candidate = candidates[index];
        m_places.add(pairOf(observed.layout.index(), candidate.key), index < numberInCell ? Place::InCell : Place::OutOfLine);
        if (candidate.isNew)
            keysToAppend.append(candidate.key);
    }
    m_keysToAppend.add(observed.layout.index(), WTF::move(keysToAppend));
}

std::span<const PropertyKeyID> LayoutAdvice::keysToAppendTo(LayoutID layout) const
{
    return packs(layout) ? m_keysToAppend.find(layout.index())->value.span() : std::span<const PropertyKeyID> { };
}

LayoutAdvice::Place LayoutAdvice::placeOf(LayoutID layout, PropertyKeyID key) const
{
    auto found = m_places.find(pairOf(layout.index(), key));
    return found == m_places.end() ? Place::Unadvised : found->value;
}

size_t LayoutAdvice::kindOfUnit(LayoutID layout, PropertyKeyID key) const
{
    OptionSet<ObservedValue> values = isExact(layout) ? valuesOf(layout, key) : OptionSet<ObservedValue> { };
    return !values ? 0 : values == ObservedValue::Reference ? 1 : values == ObservedValue::Int32 ? 2 : values == ObservedValue::Boolean ? 3 : 4;
}

OptionSet<ObservedValue> LayoutAdvice::valuesOf(LayoutID layout, PropertyKeyID key) const
{
    if (isExact(layout))
        return m_valuesByLayout.getOptional(pairOf(layout.index(), key)).value_or(OptionSet<ObservedValue> { });
    auto found = layout.index() < m_groupOfLayout.size() ? m_valuesByGroup.find(pairOf(m_groupOfLayout[layout.index()], key)) : m_valuesByGroup.end();
    if (found == m_valuesByGroup.end())
        return { };
    auto own = m_valuesByLayout.find(pairOf(layout.index(), key));
    return own == m_valuesByLayout.end() ? found->value : own->value;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
