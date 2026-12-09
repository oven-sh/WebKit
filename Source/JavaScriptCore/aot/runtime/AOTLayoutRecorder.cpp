/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLayoutRecorder.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTObject.h"
#include "AOTProgramIdentifiers.h"
#include "DeferGCInlines.h"
#include "HeapIterationScope.h"
#include "JSCInlines.h"
#include "SubspaceInlines.h"
#include <wtf/FilePrintStream.h>
#include <wtf/FileSystem.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/ProcessID.h>
#include <wtf/text/MakeString.h>

namespace JSC { namespace AOT {

namespace {

struct RecordedProperty {
    void add(JSValue value, bool isKept)
    {
        numberPresent += isKept;
        if (value.isUndefined())
            return;
        numberWithValue += isKept;
        if (value.isNull())
            return;
        if (value.isBoolean())
            values.add(RecordedValue::Boolean);
        else if (value.isCell())
            values.add(RecordedValue::Cell);
        else
            values.add(value.isInt32AsAnyInt() && value.asInt32AsAnyInt() >= minInlineInt32 ? RecordedValue::Int32 : RecordedValue::Other);
    }

    RefPtr<UniquedStringImpl> name;
    OptionSet<RecordedValue> values { };
    uint64_t numberPresent { 0 };
    uint64_t numberWithValue { 0 };
};

struct RecordedLayout {
    // The fields come first. A name that the program does not spell may be its data, and is not written down.
    RecordedProperty& extraProperty(const ProgramIdentifiers& identifiers, UniquedStringImpl* name)
    {
        constexpr size_t maxProperties = 1024;
        if (auto found = placesOfNames.find(name); found != placesOfNames.end())
            return properties[found->value];
        if (properties.size() >= maxProperties || !identifiers.numberOf(name))
            return unnamed;
        placesOfNames.add(name, properties.size());
        properties.append({ name });
        return properties.last();
    }

    uint64_t numberKept { 0 };
    uint64_t bytesKept { 0 };
    Vector<RecordedProperty> properties;
    RecordedProperty unnamed;
    HashMap<UniquedStringImpl*, unsigned> placesOfNames;
};

} // anonymous namespace

static void addObjectToRecordedLayout(Object& object, RecordedLayout& recorded, HashMap<Structure*, WTF::Vector<PropertyTableEntry>>& propertiesOfStructures)
{
    auto fields = object.layout().fields();
    for (size_t index = recorded.properties.size(); index < fields.size(); ++index) {
        UniquedStringImpl* name = fields[index].isPrivate() ? nullptr : identifiersOf(object.instance()).uid(fields[index].name);
        recorded.properties.append({ name });
        if (name)
            recorded.placesOfNames.add(name, index);
    }

    bool isKept = object.vm().heap.isMarked(&object);
    size_t bytes = object.cellSize();
    for (size_t index = 0; index < fields.size(); ++index) {
        const FieldData& field = fields[index];
        if (!object.isInSlot(field))
            continue;
        // Reading a deferred closure would make it.
        bool isUnusual = field.attributes() || field.isPrivate() || field.slot.representation() == SlotRepresentation::DeferredClosure;
        if (isUnusual)
            recorded.properties[index].values.add(RecordedValue::IsUnusual);
        recorded.properties[index].add(isUnusual ? jsNull() : object.read(field), isKept);
        bytes += field.isOutOfLine() ? extensionGranuleSize : 0;
    }

    if (JSObject* extra = object.extraProperties()) {
        Structure* structure = extra->structure();
        bytes += extra->cellSize() + structure->outOfLineCapacity() * sizeof(EncodedJSValue);
        if (hasIndexedProperties(extra->indexingType()))
            recorded.unnamed.values.add(RecordedValue::IsExtra);
        for (const PropertyTableEntry& entry : propertiesOfStructures.ensure(structure, [&] { return structure->getPropertiesConcurrently(); }).iterator->value) {
            RecordedProperty& property = recorded.extraProperty(identifiersOf(object.instance()), entry.key());
            property.values.add(RecordedValue::IsExtra);
            if (entry.attributes())
                property.values.add(RecordedValue::IsUnusual);
            if (JSValue value = extra->getDirect(entry.offset()); value && !(entry.attributes() & PropertyAttribute::Accessor))
                property.add(value, isKept);
        }
    }

    recorded.numberKept += isKept;
    recorded.bytesKept += isKept ? bytes : 0;
}

static void printRecordedProperty(PrintStream& out, const RecordedProperty& property)
{
    UniquedStringImpl* name = property.name.get();
    bool hasName = name && StringView(name).find([](char16_t c) { return !isCharacterOfRecordedName(c); }) == notFound;
    OptionSet<RecordedValue> values = hasName ? property.values : property.values | RecordedValue::IsUnusual;
    out.println("K ", static_cast<unsigned>(values.toRaw()), " ", property.numberPresent, " ", property.numberWithValue, " ", !hasName ? "-" : name->isSymbol() ? "s" : "t", hasName ? StringView(name) : emptyStringView());
}

void recordLayouts(VM& vm)
{
    if (!isMainThread())
        return;

    static NeverDestroyed<Vector<std::unique_ptr<RecordedLayout>>> layouts;
    {
        DeferGCForAWhile deferGC(vm);
        HeapIterationScope scope(vm.heap);
        HashMap<Structure*, WTF::Vector<PropertyTableEntry>> propertiesOfStructures;
        vm.cellSpace().forEachLiveCell([&](HeapCell* cell, HeapCell::Kind) {
            if (static_cast<JSCell*>(cell)->classInfo() != Object::info())
                return;
            auto& object = *static_cast<Object*>(cell);
            size_t index = object.layout().index;
            if (index >= layouts->size())
                layouts->grow(index + 1);
            if (!layouts->at(index))
                layouts->at(index) = makeUniqueWithoutFastMallocCheck<RecordedLayout>();
            addObjectToRecordedLayout(object, *layouts->at(index), propertiesOfStructures);
        });
    }

    // Each time, because a server ends by a signal.
    String path = makeStringByReplacingAll(String::fromUTF8(byteCast<char>(Options::aotLayoutProfilePath())), "%p"_s, String::number(getCurrentProcessID()));
    String temporaryPath = makeString(path, '.', getCurrentProcessID());
    auto out = FilePrintStream::open(makeUTF8CString(temporaryPath), "wx"_s);
    if (!out) {
        static bool hasWarned;
        dataLogLnIf(!std::exchange(hasWarned, true), "warn: cannot write the layout profile to ", path);
        return;
    }
    out->println("aot-order v1");
    for (size_t index = 0; index < layouts->size(); ++index) {
        RecordedLayout* recorded = layouts->at(index).get();
        if (!recorded)
            continue;
        out->println("L ", index, " ", recorded->numberKept, " ", recorded->bytesKept);
        for (const RecordedProperty& property : recorded->properties)
            printRecordedProperty(*out, property);
        if (recorded->unnamed.values)
            printRecordedProperty(*out, recorded->unnamed);
    }
    out = nullptr;
    FileSystem::moveFile(temporaryPath, path);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
