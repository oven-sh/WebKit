/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "Exposure.h"

#include "AbstractSlotVisitorInlines.h"
#include "JSCInlines.h"
#include "JSWeakMap.h"
#include "LoopHolds.h"
#include "VMGroup.h"
#include "WeakMapImplInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

namespace Exposure {

class ChildVisitor final : public AbstractSlotVisitor {
public:
    ChildVisitor(VM& vm, const ScopedLambda<void(JSCell*)>& function)
        : AbstractSlotVisitor(vm.heap.collector(), { }, opaqueRoots())
        , m_function(function)
    {
        m_ignoreNewOpaqueRoots = true;
    }

    void appendUnbarriered(JSCell* cell) final
    {
        if (cell)
            m_function(cell);
    }

    void appendHiddenUnbarriered(JSCell* cell) final { appendUnbarriered(cell); }
    void markAuxiliary(const void*) final { }
    bool isFirstVisit() const final { return false; }
    bool isMarked(const void*) const final { return true; }
    bool isMarked(MarkedBlock&, HeapCell*) const final { return true; }
    bool isMarked(PreciseAllocation&, HeapCell*) const final { return true; }
    // Only this thread can change a local cell, and it may have the lock.
    bool mutatorsAreStopped() const final { return true; }
    void didRace(const VisitRaceKey&) final { }
    void reportExtraMemoryVisited(size_t) final { }
#if ENABLE(RESOURCE_USAGE)
    void reportExternalMemoryVisited(size_t) final { }
#endif
    void append(const ConservativeRoots&) final { }
    void visitAsConstraint(const JSCell*) final { }
    void addParallelConstraintTask(RefPtr<SharedTask<void(AbstractSlotVisitor&)>>) final { }
    void addParallelConstraintTask(RefPtr<SharedTask<void(SlotVisitor&)>>) final { }

private:
    static ConcurrentPtrHashSet& opaqueRoots()
    {
        static NeverDestroyed<ConcurrentPtrHashSet> roots;
        return roots;
    }

    const ScopedLambda<void(JSCell*)>& m_function;
};

// All threads use the cells of code, and the program gets no object out of those.
static NEVER_INLINE JSCell* trackedCellOfNonObject(JSCell* cell)
{
    if (auto* structure = dynamicDowncast<Structure>(cell))
        return structure->hasMonoProto() ? structure->storedPrototypeObject() : nullptr;
    if (cell->isSymbol() || cell->isHeapBigInt() || cell->inherits<ExecutableBase>() || cell->inherits<CodeBlock>() || cell->inherits<SymbolTable>() || cell->inherits<UnlinkedCodeBlock>() || cell->inherits<UnlinkedFunctionExecutable>())
        return nullptr;
    return cell;
}

static ALWAYS_INLINE JSCell* trackedCellOf(JSCell* cell)
{
    return cell->isObject() ? cell : cell->isString() ? nullptr : trackedCellOfNonObject(cell);
}

static NEVER_INLINE void forEachChild(VM& vm, JSCell* cell, const ScopedLambda<void(JSCell*)>& function)
{
    ChildVisitor visitor(vm, function);
    cell->methodTable()->visitChildren(cell, visitor);
    if (cell->type() == JSWeakMapType) {
        MarkedArgumentBuffer entries;
        uncheckedDowncast<JSWeakMap>(cell)->takeSnapshot(entries);
        for (size_t index = 1; index < entries.size(); index += 2)
            static_cast<AbstractSlotVisitor&>(visitor).appendUnbarriered(entries.at(index));
    }
}

bool publish(VM& vm, JSCell* root)
{
    Vector<JSCell*, 64> pending;
    auto visitCell = [&](JSCell* child) ALWAYS_INLINE_LAMBDA {
        if (JSCell* cell = trackedCellOf(child); cell && !cell->isExposed()) {
            cell->setIsExposed();
            pending.append(cell);
        }
    };
    auto visit = [&](JSValue value) ALWAYS_INLINE_LAMBDA {
        if (value && value.isCell())
            visitCell(value.asCell());
    };
    bool foundObject = false;
    for (visitCell(root); !pending.isEmpty();) {
        JSCell* cell = pending.takeLast();
        foundObject |= cell->isObject();
        Structure* structure = cell->structure();
        if ((cell->type() != FinalObjectType && cell->type() != ArrayType) || hasAnyArrayStorage(cell->indexingType()) || structure->outOfLineSize()) {
            LoopHolds::releaseVectors(vm);
            forEachChild(vm, cell, visitCell);
            continue;
        }
        JSObject* object = asObject(cell);
        if (structure->hasMonoProto())
            visit(structure->storedPrototype());
        for (unsigned offset = structure->inlineSize(); offset--;)
            visit(object->inlineStorage()[offset].get());
        for (unsigned index = hasContiguous(object->indexingType()) ? object->butterfly()->publicLength() : 0; index--;)
            visit(object->butterfly()->contiguous().at(object, index).get());
    }
    publicationFence();
    return foundObject;
}

uint8_t& profileOf(const void* instruction)
{
    static uint8_t profiles[1 << 22];
    return profiles[std::bit_cast<uintptr_t>(instruction) * 0x9e3779b97f4a7c15 >> 42];
}

static void verifierReports(const String& finding)
{
    static Lock lock;
    static NeverDestroyed<HashSet<String>> findings;
    Locker locker { lock };
    if (findings->add(finding).isNewEntry)
        dataLogLn("Exposure: ", finding);
}

void didPublishLate(const JSCell* owner, void* caller)
{
    verifierReports(toString("late ", owner->classInfo()->className, " ", RawPointer(caller)));
}

void verifyFrom(VM& vm, JSCell* root)
{
    HashSet<JSCell*> seen { root };
    for (Vector<JSCell*> pending { root }; !pending.isEmpty();) {
        JSCell* parent = pending.takeLast();
        forEachChild(vm, parent, [&](JSCell* child) {
            JSCell* cell = trackedCellOf(child);
            if (!cell || !seen.add(cell).isNewEntry)
                return;
            if (cell->isExposed() || !cell->isObject())
                pending.append(cell);
            else
                verifierReports(toString("edge ", parent->classInfo()->className, " to ", cell->classInfo()->className));
        });
    }
}

} // namespace Exposure

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationPublish, void, (JSCell* cell))
{
    Exposure::publish(*VMGroup::currentVM(), cell);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationVerifyLocal, void, (JSCell* cell))
{
    if (cell->isObject() && !cell->isExposed() && &cell->owningVM() != VMGroup::currentVM())
        Exposure::verifierReports(toString("use ", cell->classInfo()->className));
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
