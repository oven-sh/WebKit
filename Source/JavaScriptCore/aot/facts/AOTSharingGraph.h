/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTSharingFlow.h"

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

// Of an access that the analysis has not seen.
enum class Risk : uint8_t {
    None,
    NeedsSharedForm,
    Unsafe, // Another thread may be using the object with code that counts on being alone.
};

// What is kept of a Flow to judge such an access by its object. Here a Side is where code really runs.
struct Graph {
    using Age = uint64_t;
    static constexpr Age anyAge = std::numeric_limits<Age>::max();
    static constexpr Object anyPrimitive = numberObject; // Only what it inherits matters.
    static constexpr std::array sides { Side::Main, Side::Thread };

    template<typename Item> using Few = Vector<Item, 0, CrashOnOverflow, 1>;

    template<typename Value> struct BySide {
        Value& operator[](Side side) { return values[std::to_underlying(side)]; }
        const Value& operator[](Side side) const { return values[std::to_underlying(side)]; }
        std::array<Value, 2> values { };
    };

    struct Part {
        Key key;
        BySide<Risk> ofRead;
        Age age { 0 };
        Few<Object> contents;
    };

    struct OfObject {
        Age publishedBy { 0 };
        bool isAlwaysPublished { false };
        bool passesOnContents { false };
        bool isAccessor { false };
        bool mayInheritUnknown { false };
        BySide<Risk> ofRead; // Under a key that has no part.
        BySide<Risk> ofReadOfAnyKey;
        BySide<Risk> ofWrite;
        BySide<Risk> ofLookupByHeir; // Under a key that has no part.
        BySide<bool> mayBeKeptByAnother; // Which has not published it yet, or never does.
        BySide<Object> addedByUnknownCode;
        Few<Part> parts;
        Few<Object> prototypes; // Without the built-in ones that the program leaves alone once there are threads.
    };

    struct UseOfValue {
        BlockID block;
        ValueID operation; // None for a terminator.
        BySide<bool> isOn;
        Age age { 0 }; // When the operation is over.
    };

    struct OfValue {
        ValueID id;
        uint32_t positionOfLastUse { 0 };
        BySide<Few<Object>> objects;
        Few<UseOfValue> uses;
    };

    struct OfFunction {
        const BodyIndex* body { nullptr };
        bool isOfLibrary { false };
        Few<OfValue> values; // Those that are used.
        // Where they may run once there are threads.
        BySide<BitVector> blocks;
        BySide<BitVector> operations;
    };

    // What a reference may refer to.
    struct Referent {
        Object object;
        Age age { anyAge };
        bool isNeverHandedOver { false }; // It was reached in a way that publishes nothing.
    };
    using Referents = Vector<Referent, 4>;

    // No key stands for all.
    Key keyOf(PropertyKeyID id) const { return id && id.index() < keys.size() ? keys[id.index()] : Key(); }
    // Nothing if the load may find anything. A wildcard stands for all properties.
    std::optional<Referents> load(const Referents&, Key, bool asksPrototypes, Side) const;
    bool isUnknown(Object object, Side side) const { return objects[object.index()].addedByUnknownCode[side] == object; }
    bool handsOverCaptures(const Referents& closures, Side) const;
    Risk riskOfRead(const Referents&, Key, bool asksPrototypes, Side) const;
    Risk riskOfWrite(const Referents&, Side) const;

    Vector<OfObject> objects;
    Vector<OfFunction> functions;
    Vector<Object> variables; // None for those of the library.
    Vector<Key> keys;
    Vector<Key> keysOnObjectPrototype;
    MapOfWords<Vector<Object>> environmentsByLayout;
    MapOfWords<Vector<Object>> closuresByFunction;
};

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
