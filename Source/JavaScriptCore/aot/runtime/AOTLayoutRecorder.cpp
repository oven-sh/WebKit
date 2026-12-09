/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLayoutRecorder.h"

#if ENABLE(AOT)

#include "AOTImage.h"
#include "AOTObjectInternal.h"
#include "AOTObjectModel.h"
#include "AOTObservedValue.h"
#include "AOTProgramIdentifiers.h"
#include "HeapIterationScope.h"
#include "JSCInlines.h"
#include "MarkedSpaceInlines.h"
#include "SubspaceInlines.h"
#include <wtf/MonotonicTime.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/StdMap.h>
#include <wtf/text/StringBuilder.h>

#if OS(LINUX) && !defined(BUN_HARDENED)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace JSC { namespace AOT {

void (*recordLayoutsBeforeCollection)(VM&);

#if OS(LINUX) && !defined(BUN_HARDENED)

namespace {

struct RecordedName {
    void note(JSValue value, bool isSurvivor)
    {
        if (!value)
            return;
        if (value.isUndefinedOrNull())
            values.add(ObservedValue::UndefinedOrNull);
        else if (value.isBoolean())
            values.add(ObservedValue::Boolean);
        else if (value.isCell())
            values.add(ObservedValue::Reference);
        else
            values.add(value.isInt32AsAnyInt() && value.asInt32AsAnyInt() >= minInlineInt32 ? ObservedValue::Int32 : ObservedValue::Other);
        ++objectsWithName;
        objectsWithValue += !value.isUndefined();
        survivorsWithValue += !value.isUndefined() && isSurvivor;
    }

    OptionSet<ObservedValue> values;
    uint64_t objectsWithName { 0 };
    uint64_t objectsWithValue { 0 };
    uint64_t survivorsWithValue { 0 };
};

struct SampleOfRecordedLayout {
    Object* first { nullptr };
    uint64_t objects { 0 };
    uint64_t survivors { 0 };
    Vector<RecordedName> fields;
    HashMap<UniquedStringImpl*, RecordedName> extraProperties;
};

// The counts of objects add up over the samples. Those of survivors are from the sample that had the most.
struct RecordedLayout {
    uint64_t objects { 0 };
    uint64_t survivors { 0 };
    StdMap<std::string, RecordedName> names;
};

class LayoutRecorder {
    WTF_MAKE_NONCOPYABLE(LayoutRecorder);
public:
    explicit LayoutRecorder(int file)
        : m_file(file)
    {
    }

    void sample(VM& vm)
    {
        if (!vm.hasCompiledCode() || vm.heap.collectionScope() || vm.heap.isDeferred())
            return;
        // A sample takes as long as the heap is large, and a collection may take next to nothing.
        MonotonicTime start = MonotonicTime::now();
        if (Locker locker { m_lock }; m_timeSpent > 1_s + (start - m_creationTime) / 2)
            return;
        vm.heap.assertIsExclusiveAccessHolder();
        DeferGCForAWhile deferGC(vm);
        HashMap<const LayoutData*, SampleOfRecordedLayout> samples;
        {
            HeapIterationScope scope(vm.heap);
            vm.cellSpace().forEachLiveCell([&](HeapCell* cell, HeapCell::Kind) {
                if (auto* object = dynamicDowncast<Object>(static_cast<JSCell*>(cell)))
                    note(samples.add(&object->layout(), SampleOfRecordedLayout { }).iterator->value, *object, vm.heap.isMarked(object));
            });
        }
        Locker locker { m_lock };
        for (auto& [layout, sample] : samples)
            merge(vm, *layout, sample);
        write();
        m_timeSpent += MonotonicTime::now() - start;
    }

    // After every sample, since a server is ended by a signal.
    bool write() const
    {
        auto share = [](uint64_t some, uint64_t all) {
            return all ? (some * wholeObservedShare + all / 2) / all : 0;
        };
        StringBuilder out;
        out.append("aot-order v1\nH "_s, Image::current()->header().fingerprintOfLayouts, '\n');
        for (auto& [index, layout] : m_layouts) {
            out.append("L "_s, index, ' ', layout.survivors, '\n');
            for (auto& [text, name] : layout.names) {
                uint64_t shareWithValue = std::max(share(name.objectsWithValue, layout.objects), share(name.survivorsWithValue, layout.survivors));
                out.append("N "_s, static_cast<unsigned>(name.values.toRaw()), ' ', std::max(share(name.objectsWithName, layout.objects), shareWithValue), ' ', shareWithValue, ' ', StringView::fromLatin1(text.c_str()), '\n');
            }
        }
        std::span<const Latin1Character> bytes = out.span8();
        return pwrite(m_file, bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size()) && !ftruncate(m_file, bytes.size());
    }

private:
    static void note(SampleOfRecordedLayout& sample, Object& object, bool isSurvivor)
    {
        const LayoutData& layout = object.layout();
        if (!sample.objects++) {
            sample.first = &object;
            sample.fields.grow(layout.numberOfFields);
        }
        sample.survivors += isSurvivor;
        for (const FieldData& field : layout.fields()) {
            RecordedName& name = sample.fields[layout.indexOf(field)];
            if (field.attributes() || field.isPrivate() || field.slot.representation() == SlotRepresentation::DeferredClosure)
                name.values.add(ObservedValue::NotPlain);
            else if (object.isInSlot(field)) // To read any other may allocate.
                name.note(object.read(field), isSurvivor);
            else if (field.flags & fieldMayExistWithoutStorage && object.isInKeyOrder(object.state(), field))
                name.note(jsUndefined(), isSurvivor);
        }
        JSObject* extra = extraPropertiesIfCreated(object);
        if (!extra)
            return;
        bool hasAttributesOfItsOwn = object.orderWord() & orderWordIntegrityBits;
        extra->structure()->forEachPropertyConcurrently([&](const PropertyTableEntry& entry) {
            RecordedName& name = sample.extraProperties.add(entry.key(), RecordedName { }).iterator->value;
            if (entry.attributes() & PropertyAttribute::AccessorOrCustomAccessorOrValue || (entry.attributes() && !hasAttributesOfItsOwn))
                name.values.add(ObservedValue::NotPlain);
            else
                name.note(extra->getDirect(entry.offset()), isSurvivor);
            return true;
        });
    }

    void merge(VM& vm, const LayoutData& data, const SampleOfRecordedLayout& sample)
    {
        State& state = sample.first->state();
        RecordedLayout& layout = m_layouts[data.index];
        layout.objects += sample.objects;
        bool hasMostSurvivors = sample.survivors >= layout.survivors;
        if (hasMostSurvivors) {
            layout.survivors = sample.survivors;
            for (auto& [text, name] : layout.names)
                name.survivorsWithValue = 0;
        }
        auto add = [&](UniquedStringImpl* key, const RecordedName& seen, OptionSet<ObservedValue> more) {
            if (key->isSymbol() || !isNameThatLayoutProfileHolds(*key))
                return;
            std::string text;
            for (char16_t character : StringView(*key).codeUnits())
                text.push_back(static_cast<char>(character));
            RecordedName& name = layout.names[text];
            name.values.add(seen.values | more);
            name.objectsWithName += seen.objectsWithName;
            name.objectsWithValue += seen.objectsWithValue;
            name.survivorsWithValue += hasMostSurvivors ? seen.survivorsWithValue : 0;
        };
        RuntimeLayoutTable& layouts = state.objects->layouts;
        for (const FieldData& field : data.fields()) {
            if (field.isPrivate() || !layouts.hasStringKey(field))
                continue;
            UniquedStringImpl* key = layouts.nameOf(vm, field);
            add(key, sample.fields[data.indexOf(field)], sample.extraProperties.contains(key) ? ObservedValue::OutsideItsSlot : OptionSet<ObservedValue> { });
        }
        for (auto& [key, seen] : sample.extraProperties) {
            if (!key->isSymbol() && identifiersOf(state.instance).numberOf(key))
                add(key, seen, { });
        }
    }

    const int m_file;
    const MonotonicTime m_creationTime { MonotonicTime::now() };
    Lock m_lock;
    Seconds m_timeSpent;
    StdMap<uint32_t, RecordedLayout> m_layouts;
};

} // anonymous namespace

ASCIILiteral startLayoutRecording(const char* path)
{
    RELEASE_ASSERT(Image::current() && !recordLayoutsBeforeCollection);
    int file = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (file < 0)
        return "the file cannot be written"_s;
    // A child of the program inherits the path.
    if (flock(file, LOCK_EX | LOCK_NB)) {
        close(file);
        return { };
    }
    static LazyNeverDestroyed<LayoutRecorder> recorder;
    recorder.construct(file);
    if (!recorder->write()) {
        close(file);
        return "the file cannot be written"_s;
    }
    recordLayoutsBeforeCollection = [](VM& vm) {
        recorder->sample(vm);
    };
    return { };
}

#else

ASCIILiteral startLayoutRecording(const char*)
{
    return "this build of Bun does not record layouts on this system"_s;
}

#endif

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
