/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSCInlines.h"
#include "VMGroup.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

ALWAYS_INLINE JSValue loadPropertyWithoutLock(JSCell* object, PropertyOffset offset)
{
    auto wordAt = [](const void* base, ptrdiff_t bytes) {
        return WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<EncodedJSValue*>(static_cast<const char*>(base) + bytes));
    };
    const void* storage = isInlineOffset(offset) ? object : std::bit_cast<const void*>(wordAt(object, JSObject::butterflyOffset()));
    return JSValue::decode(wordAt(storage, offsetRelativeToBase(offset)));
}

ALWAYS_INLINE StructureID loadStructureIDWithoutLock(JSCell* cell)
{
    static_assert(!JSCell::structureIDOffset());
    return std::bit_cast<StructureID>(WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<uint32_t*>(cell)));
}

ALWAYS_INLINE JSValue tryLoadPropertyOfStructure(JSCell* object, StructureID structureID, PropertyOffset offset)
{
    JSValue value = loadPropertyWithoutLock(object, offset);
    if ((ThreadLocks::wordOf(object).load(std::memory_order_acquire) & ThreadLocks::heldBit) || loadStructureIDWithoutLock(object) != structureID)
        return { };
    return value;
}

ALWAYS_INLINE JSCell* loadPrototypeWithoutLock(JSCell* object, StructureID structureID)
{
    Structure* structure = structureID.decode();
    if (structure->hasMonoProto())
        return structure->storedPrototypeObject();
    JSValue prototype = loadPropertyWithoutLock(object, knownPolyProtoOffset);
    return prototype.isCell() && loadStructureIDWithoutLock(object) == structureID ? prototype.asCell() : nullptr;
}

inline bool structureTellsWherePropertiesAre(Structure* structure)
{
    return structure->isObject() && structure->propertyAccessesAreCacheable() && !structure->needImpurePropertyWatchpoint()
        && !structure->isProxy() && !structure->isCompiledStructure() && !isCompiledCalleeType(structure->typeInfo().type());
}

inline bool structureTellsWhatIsAbsent(Structure* structure, bool acceptsGlobalObject = false)
{
    JSType type = structure->typeInfo().type();
    return !structure->isDictionary() && structure->propertyAccessesAreCacheableForAbsence() && !structure->typeInfo().overridesGetPrototype()
        && (type < FirstScopeType || type > LastScopeType || (acceptsGlobalObject && type == GlobalObjectType));
}

inline bool tryFlattenForCaching(VM& vm, JSCell* object)
{
    Structure* structure = object->structure();
    if (!structure->isDictionary() || !structure->canFlattenForCaching() || !structure->prototypeQueriesAreCacheable() || structure->isCompiledStructure())
        return false;
    structure->flattenDictionaryStructure(vm, asObject(object));
    return true;
}

// An object and its prototypes before a lookup, as far as their structures tell what a lookup finds. An object never gets a
// structure back. So if they are unchanged after the lookup, that is what it went through, and its result goes for those structures.
class PrototypeChainSnapshot {
    WTF_FORBID_HEAP_ALLOCATION_ALLOWING_PLACEMENT_NEW;
public:
    static constexpr unsigned maxDepth = 11;

    struct Link {
        JSCell* object;
        Structure* structure;
        unsigned polyProtoChanges;
    };

    // Empty for null. A global object has variables besides, so only a lookup that has got past them may accept one.
    ALWAYS_INLINE explicit PrototypeChainSnapshot(JSCell* object, bool acceptsGlobalObject = false)
        : m_obstacle(object)
    {
        while (m_obstacle && m_links.size() <= maxDepth) {
            Structure* structure = loadStructureIDWithoutLock(m_obstacle).decode();
            if (!structureTellsWherePropertiesAre(structure))
                break;
            m_links.append({ m_obstacle, structure, structure->hasPolyProto() ? VMGroup::polyProtoChanges(m_obstacle).load() : 0 });
            if (!structureTellsWhatIsAbsent(structure, acceptsGlobalObject))
                break;
            m_obstacle = loadPrototypeWithoutLock(m_obstacle, structure->id());
        }
        WTF::loadLoadFence();
    }

    std::span<const Link> links() const LIFETIME_BOUND { return m_links.span(); }
    const Link& operator[](size_t depth) const LIFETIME_BOUND { return m_links[depth]; }

    // The object that the snapshot could not get past.
    JSCell* obstacle() const { return m_obstacle; }
    bool reachesObstacle(size_t depth) const { return m_obstacle && (depth == notFound || m_links[depth].object == m_obstacle); }

    // Without a holder, that of the last prototype. notFound if the snapshot does not get there.
    size_t depthOf(JSCell* holder) const
    {
        return m_links.findIf([&](auto& link) {
            return holder ? link.object == holder : !m_obstacle && link.structure->hasMonoProto() && link.structure->storedPrototype().isNull();
        });
    }

    bool isUnchanged(size_t firstDepth, size_t lastDepth) const
    {
        WTF::loadLoadFence();
        for (size_t i = firstDepth; i <= lastDepth; ++i) {
            auto [object, structure, polyProtoChanges] = m_links[i];
            if (loadStructureIDWithoutLock(object) != structure->id())
                return false;
            // A poly proto object can have had another prototype in between.
            if (i < lastDepth && structure->hasPolyProto() && (loadPrototypeWithoutLock(object, structure->id()) != m_links[i + 1].object || VMGroup::polyProtoChanges(object) != polyProtoChanges))
                return false;
        }
        return true;
    }

private:
    Vector<Link, maxDepth + 1> m_links;
    JSCell* m_obstacle;
};

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
