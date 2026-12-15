/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharingGraph.h"

#if ENABLE(AOT)

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

static bool isPublishedInGraph(const Graph::OfObject& data, const Graph::Referent& referent)
{
    return data.isAlwaysPublished || (data.publishedBy & referent.age);
}

static bool hidesContentsInGraph(const Graph::OfObject& data, const Graph::Referent& holder, Side side)
{
    return holder.isNeverHandedOver || (side == Side::Thread && isPublishedInGraph(data, holder) && !data.passesOnContents);
}

std::optional<Graph::Referents> Graph::load(const Referents& holders, Key key, bool asksPrototypes, Side side) const
{
    Referents found;
    MapOfWords<size_t> places;
    auto add = [&](Object object, Age age, bool isNeverHandedOver) {
        size_t place = places.add(object.index(), found.size()).iterator->value;
        if (place == found.size())
            found.append({ object, 0 });
        found[place].age |= age;
        found[place].isNeverHandedOver |= isNeverHandedOver;
    };
    auto matches = [&](Key other) {
        if (!key)
            return other != Slot::Prototype;
        return key.isWildcard() ? other.isProperty() : other == key || (other.isWildcard() && other.kind() == key.kind());
    };
    auto search = [&](const Referent& holder) {
        const OfObject& data = objects[holder.object.index()];
        bool isPublished = isPublishedInGraph(data, holder);
        bool isNeverHandedOver = hidesContentsInGraph(data, holder, side);
        for (const Part& part : data.parts) {
            if (!matches(part.key))
                continue;
            for (Object object : part.contents)
                add(object, isPublished ? anyAge : holder.age | part.age, isNeverHandedOver);
        }
        // A full set hides objects behind the Unknown object without publishing them.
        if (Object unknown = data.addedByUnknownCode[side]; unknown && key.kind() != Key::Kind::Capture)
            add(unknown, anyAge, holder.isNeverHandedOver);
    };
    for (const Referent& holder : holders) {
        const OfObject& data = objects[holder.object.index()];
        // What a closure has captured does not escape with it.
        if (isUnknown(holder.object, side) && !key.isProperty() && key.kind() != Key::Kind::Private)
            return std::nullopt;
        search(holder);
        if (!asksPrototypes)
            continue;
        for (Object prototype : data.prototypes)
            search({ prototype, anyAge, hidesContentsInGraph(data, holder, side) });
        // All that a built-in prototype holds has escaped.
        if (data.mayInheritUnknown && key != Key::element())
            add(unknownObject, anyAge, false);
    }
    if (asksPrototypes && key != Key::element() && (found.isEmpty() || !key || key.isWildcard() || keysOnObjectPrototype.contains(key)))
        add(unknownObject, anyAge, false);
    if (found.containsIf([&](const Referent& referent) { return objects[referent.object.index()].isAccessor; }))
        return std::nullopt;
    return found;
}

// If threads run unknown code, a closure that has escaped is published with all that it has captured.
bool Graph::handsOverCaptures(const Referents& closures, Side side) const
{
    return std::ranges::all_of(closures, [&](const Referent& closure) {
        const OfObject& data = objects[closure.object.index()];
        return !hidesContentsInGraph(data, closure, side) && (closure.object == unknownObject ? data.passesOnContents : !isUnknown(closure.object, side));
    });
}

Risk Graph::riskOfRead(const Referents& referents, Key key, bool asksPrototypes, Side side) const
{
    Risk risk = Risk::None;
    auto ask = [&](const Referent& referent, BySide<Risk> OfObject::* ofWhole) {
        const OfObject& data = objects[referent.object.index()];
        // The Unknown object may stand for an unpublished one, whose writes are not shared.
        if (referent.isNeverHandedOver && (data.mayBeKeptByAnother[side] || isUnknown(referent.object, side)))
            risk = Risk::Unsafe;
        if (!isPublishedInGraph(data, referent))
            return;
        risk = std::max(risk, key ? (data.*ofWhole)[side] : data.ofReadOfAnyKey[side]);
        if (auto part = std::ranges::find(data.parts, key, &Part::key); part != data.parts.end())
            risk = std::max(risk, part->ofRead[side]);
    };
    for (const Referent& referent : referents) {
        ask(referent, &OfObject::ofRead);
        for (Object prototype : asksPrototypes ? objects[referent.object.index()].prototypes.span() : std::span<const Object>())
            ask({ prototype, anyAge, referent.isNeverHandedOver }, &OfObject::ofLookupByHeir);
    }
    return risk;
}

Risk Graph::riskOfWrite(const Referents& referents, Side side) const
{
    Risk risk = Risk::None;
    for (const Referent& referent : referents) {
        const OfObject& data = objects[referent.object.index()];
        if (referent.isNeverHandedOver && side == Side::Thread && referent.object != anyPrimitive)
            return Risk::Unsafe;
        if (isPublishedInGraph(data, referent))
            risk = std::max(risk, data.ofWrite[side]);
    }
    return risk;
}

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
