#pragma once

#include "PyStaticCode.h"

namespace JSC::Py {

// References, but for attributes in the order in which a dying object lets go of them

inline PyType* nativeTypeOf(JSCell* cell) { return !isForeign(cell) ? typeOf(cell) : isJSArray(cell) ? ty().list : ty().object; } // It makes no type.
inline Values itemsOf(JSObject* list)
{
    Butterfly* butterfly = list->butterfly();
    if (hasContiguous(list->indexingType())) [[likely]]
        return { butterfly->indexingPayload<JSValue>(), butterfly->publicLength() };
    if (auto* self = static_cast<PyList*>(list); self->isOpaque())
        return { self->hidden->data(), static_cast<size_t>(self->hiddenCount) };
    return hasAnyArrayStorage(list->indexingType()) ? Values { reinterpret_cast<JSValue*>(butterfly->arrayStorage()->m_vector), std::min(butterfly->publicLength(), butterfly->vectorLength()) } : Values { };
}

inline Values itemsOf(JSObject* list, bool wantsAll) { return wantsAll || ownsItems(list) || lifeOf(list) == Life::dead ? itemsOf(list) : Values { }; }

ALWAYS_INLINE void forEachProperty(JSCell* cell, Structure* structure, const auto& visit)
{
    for (JSValue value : Values { reinterpret_cast<JSValue*>(cell) + 2, std::min<size_t>(structure->maxOffset() + 1, structure->inlineCapacity()) })
        visit(value);
    for (PropertyOffset offset = firstOutOfLineOffset; offset <= structure->maxOffset(); ++offset)
        visit(asObject(cell)->getDirect(offset));
}
void findOrder(Structure*, PyType*, Runtime::PropertyOrder&); // For any thread.

template<typename Function> ALWAYS_INLINE void forEachValueIn(JSCell* cell, const Function& visit, bool wantsAll = false, bool traverses = false, bool isForPrograms = false)
{
    JSType type = cell->type();
    if (type == PyTupleType || type == ArrayType) {
        for (JSValue value : (type == ArrayType ? itemsOf(asObject(cell), wantsAll) : static_cast<PyTuple*>(cell)->span()) | std::views::reverse)
            visit(value);
        return;
    }
    Structure* structure = cell->structure();
    TRY_KEEPING_OR(return, type == CellType || structure->typeInfo().isPythonObject());
    if (type == PyInstanceType || !static_cast<const PyClassInfo*>(structure->classInfoForCells())->visitsProperties)
        forEachProperty(cell, structure, visit);
    struct Visitor : ReferenceVisitor {
        const Function& target;
    } visitor { { [](ReferenceVisitor& visitor, JSValue value) { static_cast<Visitor&>(visitor).target(value); }, wantsAll, UINT_MAX, traverses, isForPrograms }, visit };
    if (type == PyDictType) {
        auto* dict = static_cast<PyDict*>(cell);
        for (DictEntry& entry : std::span(dict->table->entries(), dict->table->entryCount))
            dict->table->hasOnlyStringKeys && !wantsAll ? void() : void(visit(entry.key)), visit(entry.value);
        visit(dict->absentCells);
    } else if (type != PyInstanceType)
        static_cast<const PyClassInfo*>(structure->classInfoForCells())->visitReferences(cell, visitor);
}
ALWAYS_INLINE void forEachReference(JSCell* cell, const auto& function)
{
    forEachValueIn(cell, [&](JSValue value) ALWAYS_INLINE_LAMBDA { isCounting(value) ? function(value.asCell()) : void(); });
}
ALWAYS_INLINE void traverse(JSCell* cell, const auto& function)
{
    forEachValueIn(cell, [&](JSValue value) ALWAYS_INLINE_LAMBDA { isCounting(value) ? function(value.asCell()) : void(); }, false, true);
}

} // namespace JSC::Py
