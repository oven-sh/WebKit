/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLayoutProfile.h"

#if ENABLE(AOT)

#include "AOTCellFormat.h"
#include "AOTTypeArena.h"
#include <wtf/HashMap.h>
#include <wtf/WeakRandom.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringHash.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace JSC { namespace AOT { namespace Typed {

auto LayoutProfile::Entry::find(PropertyKeyID key) const -> const Property*
{
    auto found = std::ranges::find(properties, key, &Property::key);
    return key && found != properties.end() ? &*found : nullptr;
}

bool LayoutProfile::Entry::wantsField(PropertyKeyID key) const
{
    const Property* property = find(key);
    return property && property->isField;
}

bool LayoutProfile::Entry::wantsInCell(PropertyKeyID key) const
{
    const Property* property = find(key);
    return property && property->liesInCell;
}

bool LayoutProfile::leavesAlone(FieldReference field) const
{
    return field.layout.index() >= m_entries.size() || field.field < m_entries[field.layout.index()].numberOfFieldsLeftAlone;
}

const LayoutProfile::Entry* findPackedLayout(const Program& program, LayoutID id)
{
    if (!program.layoutProfile || id.index() >= program.layoutProfile->entries().size())
        return nullptr;
    const LayoutProfile::Entry& entry = program.layoutProfile->entries()[id.index()];
    return entry.isPacked ? &entry : nullptr;
}

// What was only ever undefined or null is taken for a reference.
static unsigned widthOfRecordedValues(OptionSet<RecordedValue> values)
{
    values.remove(RecordedValue::IsExtra);
    if (values == RecordedValue::Boolean)
        return 1;
    return !values || values == RecordedValue::Int32 || values == RecordedValue::Cell ? 4 : 8;
}

TypeID LayoutProfile::typeOfNarrowSlot(TypeArena& types, OptionSet<RecordedValue> values)
{
    if (widthOfRecordedValues(values) == 8)
        return { };
    if (values.contains(RecordedValue::Boolean))
        return TypeTable::boolean;
    if (values.contains(RecordedValue::Int32))
        return TypeTable::int32;
    return types.withPrimitives(TypeTable::object, (cellPrimitives & ~primitivesWithLists) | Primitive::UndefinedOrNull);
}

// The properties that most often have a value go into the cell, as many as make cell and extension smallest together.
static void choosePlacesInLayoutProfile(LayoutProfile::Entry& entry, const Layout& layout, bool isInHierarchy)
{
    // An extension costs time too.
    constexpr double weightOfExtension = 2;
    constexpr unsigned widthOfHiddenWord = 4;

    AOT::stableSort(entry.properties, std::ranges::greater { }, [](const LayoutProfile::Property& property) {
        return std::pair { property.numberWithValue, property.numberPresent };
    });
    Vector<LayoutProfile::Property*, 32> fields;
    double valuesOutside = 0;
    size_t end = offsetOfFirstField + widthOfHiddenWord;
    size_t numberFixed = 0;
    for (LayoutProfile::Property& property : entry.properties) {
        // A declared field stays as it is for the objects that did nothing unusual with it.
        bool isDeclared = property.key && layout.findField(property.key);
        if (isDeclared && property.values.contains(RecordedValue::IsExtra))
            property.values.remove(RecordedValue::IsUnusual);
        // The planner keeps what a class declares in the cell if the class has a base or is one.
        if (isInHierarchy && isDeclared) {
            property.isField = property.liesInCell = true;
            end += widthOfRecordedValues(property.values);
            ++numberFixed;
            continue;
        }
        bool isExtra = property.values.contains(RecordedValue::IsExtra);
        property.isField = isExtra ? property.key && !property.values.contains(RecordedValue::IsUnusual) : property.values || property.numberPresent;
        if (!property.isField)
            continue;
        fields.append(&property);
        valuesOutside += static_cast<double>(property.numberWithValue) / entry.numberKept;
    }

    size_t bestCount = 0;
    double bestSize = std::numeric_limits<double>::infinity();
    for (size_t count = 0;; ++count) {
        bool hasExtension = numberFixed + count < entry.properties.size();
        double sizeOfExtension = std::min(valuesOutside, 1.0) * 1.5 * offsetOfFirstExtensionSlot + valuesOutside * extensionGranuleSize;
        double size = roundUpToMultipleOf<16>(end + (hasExtension ? widthOfHiddenWord : 0)) + weightOfExtension * sizeOfExtension;
        if (size <= bestSize) {
            bestSize = size;
            bestCount = count;
        }
        if (count == fields.size())
            break;
        end += widthOfRecordedValues(fields[count]->values);
        valuesOutside -= static_cast<double>(fields[count]->numberWithValue) / entry.numberKept;
    }
    for (LayoutProfile::Property* property : fields.span().first(bestCount))
        property->liesInCell = true;
}

// An allocation lists its values up to the first that may not fit and defines the rest one by one, which cannot create a private or
// hidden field.
void LayoutProfile::findWhatIsLeftAlone(const Program& program)
{
    for (uint32_t index = 0; index < program.layouts.size(); ++index) {
        const Layout& layout = program.layouts[index];
        bool hasFieldOfAllocationAlone = isObjectLayout(layout.kind) && layout.fields.containsIf([](const Field& field) {
            return field.flags.containsAny({ FieldFlags::IsPrivate, FieldFlags::IsBrand, FieldFlags::IsHidden });
        });
        for (uint32_t field = 0; hasFieldOfAllocationAlone && field < layout.fields.size(); ++field) {
            FieldReference declaration = declarationOf(program, { LayoutID(index), field });
            size_t& number = m_entries[declaration.layout.index()].numberOfFieldsLeftAlone;
            number = std::max<size_t>(number, declaration.field + 1);
        }
    }
}

// Asked for by the line "R <seed>". Nearly all of it is wrong.
void LayoutProfile::makeUpForTesting(const Program& program, unsigned seed)
{
    WeakRandom random(seed);
    uint32_t numberOfKeys = program.types.numberOfPropertyKeys();
    m_entries.resize(program.layouts.size());
    for (size_t index = 0; index < m_entries.size(); ++index) {
        Entry& entry = m_entries[index];
        entry.isPacked = program.layouts[index].kind == LayoutKind::Record || program.layouts[index].kind == LayoutKind::Instance;
        entry.hadExtraProperties = random.getUint32(2);
        auto add = [&](PropertyKeyID key, OptionSet<RecordedValue> values) {
            constexpr std::array kinds { RecordedValue::Cell, RecordedValue::Cell, RecordedValue::Int32, RecordedValue::Boolean };
            if (key && !entry.find(key))
                entry.properties.append({ key, values | kinds[WeakRandom(seed + key.index()).getUint32(kinds.size())], 1, 1, true, !!random.getUint32(3) });
        };
        for (const Field& field : program.layouts[index].fields)
            add(field.key, { });
        for (unsigned count = entry.hadExtraProperties ? std::min(numberOfKeys, 24u) : 0; count--;)
            add(PropertyKeyID(random.getUint32(numberOfKeys)), RecordedValue::IsExtra);
    }
}

std::unique_ptr<LayoutProfile> LayoutProfile::tryCreate(const Program& program, std::span<const uint8_t> orderFiles)
{
    // Narrow slots cost time, which a layout with less than this share of the bytes does not pay back.
    constexpr double minShareOfBytes = 0.001;

    StringView text(byteCast<Latin1Character>(orderFiles));
    if (!text.contains("\nL "_s) && !text.contains("\nR "_s))
        return nullptr;

    HashMap<String, PropertyKeyID> keysByName;
    for (uint32_t index = 0; index < program.types.numberOfPropertyKeys(); ++index) {
        const PropertyKey& key = program.at(PropertyKeyID(index));
        bool isSymbol = key.kind == PropertyKeyKind::CreatedSymbol || key.kind == PropertyKeyKind::RegisteredSymbol;
        if (!key.text || (!isSymbol && key.kind != PropertyKeyKind::Text))
            continue;
        // A description that two symbols have names neither.
        if (auto added = keysByName.add(makeString(isSymbol ? 's' : 't', byteCast<Latin1Character>(program.string(key.text))), PropertyKeyID(index)); !added.isNewEntry)
            added.iterator->value = { };
    }

    auto profile = makeUniqueWithoutFastMallocCheck<LayoutProfile>();
    profile->m_entries.grow(program.layouts.size());
    Entry* entry = nullptr;
    double totalBytes = 0;
    for (StringView line : text.split('\n')) {
        Vector<StringView, 5> words;
        for (StringView word : line.split(' '))
            words.append(word);
        auto is = [&](char letter, size_t numberOfWords) {
            return words.size() == numberOfWords && words[0].length() == 1 && words[0][0] == letter;
        };
        auto number = [&](size_t place) {
            return parseInteger<uint64_t>(words[place]).value_or(0);
        };
        if (is('R', 2)) {
            profile->makeUpForTesting(program, static_cast<unsigned>(number(1)));
            profile->findWhatIsLeftAlone(program);
            return profile;
        }
        if (is('L', 4)) {
            entry = number(1) < profile->m_entries.size() ? &profile->m_entries[number(1)] : nullptr;
            if (!entry)
                continue;
            entry->numberKept += number(2);
            entry->bytesKept += number(3);
            totalBytes += number(3);
        } else if (is('K', 5) && entry) {
            PropertyKeyID key = keysByName.get(words[4].toString());
            auto* property = const_cast<Property*>(entry->find(key));
            if (!property) {
                entry->properties.append({ key, { } });
                property = &entry->properties.last();
            }
            property->values.add(OptionSet<RecordedValue>::fromRaw(number(1) % (2 * std::to_underlying(RecordedValue::IsUnusual))));
            property->numberPresent += number(2);
            property->numberWithValue += number(3);
            entry->hadExtraProperties |= property->values.contains(RecordedValue::IsExtra);
        }
    }

    for (size_t index = 0; index < program.layouts.size(); ++index) {
        Entry& entry = profile->m_entries[index];
        const Layout& layout = program.layouts[index];
        // Layouts go by their numbers, which a change of the source shifts.
        bool isSameLayout = (layout.kind == LayoutKind::Record || layout.kind == LayoutKind::Instance) && std::ranges::all_of(layout.fields, [&](const Field& field) {
            if (!field.key || !field.flags.contains(FieldFlags::IsRequired) || program.at(field.key).kind != PropertyKeyKind::Text)
                return true;
            return entry.find(field.key) || !std::ranges::all_of(program.string(program.at(field.key).text), isCharacterOfRecordedName);
        });
        if (!isSameLayout)
            entry = { };
        entry.isPacked = entry.numberKept && entry.bytesKept >= minShareOfBytes * totalBytes;
        if (entry.isPacked)
            choosePlacesInLayoutProfile(entry, layout, writtenBaseOf(layout) || !program.layoutsExpectedBelow(LayoutID(static_cast<uint32_t>(index))).empty());
    }
    if (std::ranges::none_of(profile->m_entries, &Entry::isPacked))
        return nullptr;
    profile->findWhatIsLeftAlone(program);
    return profile;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
