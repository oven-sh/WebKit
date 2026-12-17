/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTMovableFrames.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTMachineAllocation.h"
#include "AOTMachineChecker.h"
#include <wtf/BitVector.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

template<typename Member>
static bool isInMember(ptrdiff_t offset, ptrdiff_t offsetOfMember)
{
    return static_cast<size_t>(offset - offsetOfMember) < sizeof(Member);
}

bool Typed::isFixedForOneThread(ptrdiff_t offset)
{
    return isInMember<decltype(Instance::vm)>(offset, AOT_INSTANCE_OFFSET(vm)) || offset == AOT_INSTANCE_PREFIX_OFFSET(arrayAllocator)
        || isInMember<decltype(Instance::thread.asyncContextData)>(offset, AOT_INSTANCE_OFFSET(thread.asyncContextData))
        || isInMember<decltype(Instance::thread.weakRandom)>(offset, AOT_INSTANCE_OFFSET(thread.weakRandom))
        || isInMember<decltype(Instance::thread.recentThreadLocals)>(offset, AOT_INSTANCE_OFFSET(thread.recentThreadLocals))
        || isInMember<decltype(Instance::objects.enumerators)>(offset, AOT_INSTANCE_OFFSET(objects.enumerators))
        || isInMember<decltype(Instance::objects.keyLists)>(offset, AOT_INSTANCE_OFFSET(objects.keyLists))
        || isInMember<decltype(Instance::objects.distancesToAllocationSites)>(offset, AOT_INSTANCE_OFFSET(objects.distancesToAllocationSites))
        || isInMember<decltype(Instance::propertyCaches.objectPrototypeStoreStoppers)>(offset, AOT_INSTANCE_OFFSET(propertyCaches.objectPrototypeStoreStoppers))
        || isInMember<decltype(Instance::closures.closureHeaders)>(offset, AOT_INSTANCE_OFFSET(closures.closureHeaders))
        || isInMember<decltype(Instance::slimClosureHeaders)>(offset, AOT_INSTANCE_OFFSET(slimClosureHeaders));
}

// What these lead to is either the same for all threads, or never changes and lives as long as they do.
static bool isWordOfEveryThread(ptrdiff_t offset)
{
    return offset == AOT_INSTANCE_PREFIX_OFFSET(emptyString) || offset == AOT_INSTANCE_PREFIX_OFFSET(structureIDBase) || offset == AOT_INSTANCE_PREFIX_OFFSET(builtinCells)
        || isInMember<decltype(Instance::globalObject)>(offset, AOT_INSTANCE_OFFSET(globalObject))
        || isInMember<decltype(Instance::singleCharacterStrings)>(offset, AOT_INSTANCE_OFFSET(singleCharacterStrings))
        || isInMember<decltype(Instance::typeStrings)>(offset, AOT_INSTANCE_OFFSET(typeStrings))
        || isInMember<decltype(Instance::closureCells)>(offset, AOT_INSTANCE_OFFSET(closureCells))
        || isInMember<decltype(Instance::image.data)>(offset, AOT_INSTANCE_OFFSET(image.data))
        || isInMember<decltype(Instance::image.code)>(offset, AOT_INSTANCE_OFFSET(image.code))
        || isInMember<decltype(Instance::numbers.hashSecrets)>(offset, AOT_INSTANCE_OFFSET(numbers.hashSecrets))
        || isInMember<decltype(Instance::functionTables.closureWords)>(offset, AOT_INSTANCE_OFFSET(functionTables.closureWords))
        || isInMember<decltype(Instance::closures.executables)>(offset, AOT_INSTANCE_OFFSET(closures.executables))
        || isInMember<decltype(Instance::classes.classPrototypes)>(offset, AOT_INSTANCE_OFFSET(classes.classPrototypes))
        || isInMember<decltype(Instance::builtins.hostValues)>(offset, AOT_INSTANCE_OFFSET(builtins.hostValues))
        || isInMember<decltype(Instance::realm.emptyArgumentList)>(offset, AOT_INSTANCE_OFFSET(realm.emptyArgumentList))
        || isInMember<decltype(Instance::realm.objectPrototype)>(offset, AOT_INSTANCE_OFFSET(realm.objectPrototype))
        || isInMember<decltype(Instance::realm.linkTimeConstants)>(offset, AOT_INSTANCE_OFFSET(realm.linkTimeConstants))
        || isInMember<decltype(Instance::runtime.constants.keyCells)>(offset, AOT_INSTANCE_OFFSET(runtime.constants.keyCells))
        || isInMember<decltype(Instance::runtime.constants.wideKeyCells)>(offset, AOT_INSTANCE_OFFSET(runtime.constants.wideKeyCells))
        || isInMember<decltype(Instance::runtime.constants.wideStringCells)>(offset, AOT_INSTANCE_OFFSET(runtime.constants.wideStringCells))
        || isInMember<decltype(Instance::runtime.constants.bigIntCells)>(offset, AOT_INSTANCE_OFFSET(runtime.constants.bigIntCells));
}

namespace Machine {

// Finds what is computed from the Instance, and is not known to be good on every thread. None of that may outlive a call.
class ValuesOfVM {
public:
    ValuesOfVM(const Procedure& procedure, const AOTHeaps& heaps)
        : m_proc(procedure)
        , m_order(procedure.order())
        , m_liveness(procedure.liveness())
        , m_heaps(heaps)
    {
    }

    bool someOutlivesCall(std::span<const Operation* const> valuesOfProgram)
    {
        findCalls();
        if (m_calls.isEmpty())
            return false;
        m_isOfProgram.ensureSize(m_proc.numberOfOperations());
        for (const Operation* value : valuesOfProgram)
            m_isOfProgram.set(value->index());
        findValues();
        return someIsReadBehindCall();
    }

private:
    void findCalls();
    void findValues();
    bool someIsReadBehindCall();
    bool isOfEveryThread(const Operation* load) const;
    bool computesValueOfVM(const Operation*) const;
    bool isOfVM(const Operation* value) const { return value->hasNoPosition() ? isAddressInInstance(value) : m_isOfVM.get(value->index()); }

    bool hasCallBetween(Position begin, Position end) const
    {
        auto* call = std::ranges::lower_bound(m_calls, begin);
        return call != m_calls.end() && *call < end;
    }

    const Procedure& m_proc;
    const Order& m_order;
    const Liveness& m_liveness;
    const AOTHeaps& m_heaps;
    Vector<Position, 32> m_calls;
    BitVector m_isOfProgram;
    BitVector m_isOfVM;
};

void ValuesOfVM::findCalls()
{
    for (const Block* block : m_order.blocksInOrder()) {
        for (unsigned index = 0; index < block->size(); ++index) {
            if (auto* patch = block->at(index)->as<PatchOperation>(); patch && patch->mayWait())
                m_calls.append(m_order.earlyPositionOf(block, index));
        }
    }
    std::ranges::sort(m_calls);
}

bool ValuesOfVM::isOfEveryThread(const Operation* load) const
{
    for (auto* heap : { &m_heaps.AOTInstance_stringCells, &m_heaps.AOTInstance_constantCells, &m_heaps.AOTInstance_closureCells, &m_heaps.AOTInstance_moduleValues, &m_heaps.AOTInstance_globalBindings, &m_heaps.AOTInstance_classGuards }) {
        if (load->heap() == heap->index())
            return true;
    }
    HeapIndex variables = m_heaps.entire(Typed::AbstractHeap::ModuleVariables).index();
    if (load->heap() == variables || (load->heap() != rootHeapIndex && m_proc.heapTree().parentOf(load->heap()) == variables))
        return true;
    // The cell of a built-in.
    if (load->heap() == m_heaps.AOTInstance_fieldsFilledOnce.index() && load->lastChild()->opcode() == InstanceAddressOf)
        return true;
    return load->lastChild()->isArgumentReg(instanceGPR) && isWordOfEveryThread(load->offset());
}

bool ValuesOfVM::computesValueOfVM(const Operation* operation) const
{
    if (isLoad(operation->opcode()) && isOfEveryThread(operation))
        return false;
    // What a call or an allocation gives is the program's.
    if (auto* patch = operation->as<PatchOperation>(); patch && (patch->mayWait() || patch->effects.mayCollect || !patch->effects.writes.isEmpty()))
        return false;
    if (operation->opcode() >= Equal && operation->opcode() <= EqualOrUnordered)
        return false;
    return std::ranges::any_of(operation->children(), [&](const Operation* child) { return isOfVM(child); });
}

void ValuesOfVM::findValues()
{
    m_isOfVM.ensureSize(m_proc.numberOfOperations());
    for (bool didFind = true; std::exchange(didFind, false);) {
        auto note = [&](const Operation* value, bool isOfVM) {
            if (isOfVM && !m_isOfProgram.get(value->index()))
                didFind |= !m_isOfVM.set(value->index());
        };
        for (const Block* block : m_order.blocksInOrder()) {
            for (const Operation* operation : block->operations())
                note(operation, computesValueOfVM(operation));
            for (const Operation* upsilon : block->upsilons()) {
                if (upsilon->phi() && !m_liveness.isDropped(upsilon))
                    note(upsilon->phi(), isOfVM(upsilon->child(0)));
            }
        }
    }
}

bool ValuesOfVM::someIsReadBehindCall()
{
    struct Place {
        const Operation* value;
        const Block* block;
        Position position;
    };
    Vector<Place> reads;
    HashMap<const Operation*, Place> definitions;
    auto read = [&](const Operation* value, const Block* block, Position position) {
        // The allocator makes the others again behind each call.
        if (!value->hasNoPosition() && isOfVM(value))
            reads.append({ value, block, position });
    };
    auto define = [&](const Operation* value, const Block* block, Position position) {
        if (isOfVM(value))
            definitions.add(value, Place { value, block, position });
    };
    auto readOperands = [&](const Operation* operation, const Block* block, Position position) {
        forEachLeaf(m_liveness, operation, [&](const Operation*, unsigned, const Operation* leaf) { read(leaf, block, position); });
    };
    for (const Block* block : m_order.blocksInOrder()) {
        if (block->isEmpty())
            continue;
        Position head = m_order.headOf(block);
        for (const Operation* phi : block->phis())
            define(phi, block, head);
        for (const Operation* operation : m_liveness.sunkInto(block)) {
            readOperands(operation, block, head);
            define(operation, block, head);
        }
        for (unsigned index = 0; index < block->size(); ++index) {
            const Operation* operation = block->at(index);
            if (!m_liveness.standsInItsBlock(operation))
                continue;
            Position early = m_order.earlyPositionOf(block, index);
            readOperands(operation, block, early);
            define(operation, block, early + 1);
            if (operation->opcode() == Store && operation->heap() == m_heaps.frameSlots.index() && isOfVM(operation->child(0)))
                return true;
        }
        for (const Operation* upsilon : block->upsilons()) {
            if (upsilon->phi() && !m_liveness.isDropped(upsilon) && !m_liveness.isDropped(upsilon->phi()))
                read(upsilon->child(0), block, m_order.endOf(block));
        }
    }

    std::ranges::sort(reads, { }, [](const Place& place) { return place.value->index(); });
    Vector<const Operation*> lastLiveAtEnd;
    lastLiveAtEnd.fill(nullptr, m_proc.numberOfBlocks());
    while (!reads.isEmpty()) {
        auto [value, block, position] = reads.takeLast();
        Place definition = definitions.get(value);
        bool isDefinedHere = definition.block == block;
        if (hasCallBetween(isDefinedHere ? definition.position : m_order.headOf(block), position))
            return true;
        if (isDefinedHere)
            continue;
        for (const Block* predecessor : m_order.of(block).predecessors) {
            if (std::exchange(lastLiveAtEnd[predecessor->index()], value) != value)
                reads.append({ value, predecessor, m_order.endOf(predecessor) });
        }
    }
    return false;
}

} // namespace Machine

bool Typed::frameMayChangeVM(const Machine::Procedure& procedure, const AOTHeaps& heaps, std::span<const Machine::Operation* const> valuesOfProgram)
{
    return !Machine::ValuesOfVM(procedure, heaps).someOutlivesCall(valuesOfProgram);
}

bool Typed::frameMayChangeAddress(const Machine::Procedure& procedure)
{
    // That register points into the frame, and callees keep it.
    if (procedure.allocation().baseOfFarWords())
        return false;
    auto usesAddressAsValue = [](const Machine::Operation* operation) {
        auto children = operation->children();
        if (isLoad(operation->opcode()) || isStore(operation->opcode()))
            children = children.first(children.size() - 1);
        auto* patch = operation->as<Machine::PatchOperation>();
        return std::ranges::any_of(children, [&](const Machine::Operation* child) {
            const Machine::Operation* base = child->hasNoPosition() ? baseOfAddressInFrame(child) : nullptr;
            return base && !(patch && !patch->entersCompiledCode() && base->opcode() == Machine::SlotBase && base->slot()->mayChangeAddress());
        });
    };
    // The generator of a patch can take the address of a slot by itself. Nothing points to those of one word.
    return std::ranges::all_of(procedure.stackSlots(), [](auto* slot) { return slot->mayChangeAddress() || slot->byteSize() <= sizeof(uint64_t); })
        && std::ranges::none_of(procedure.order().blocksInOrder(), [&](const Machine::Block* block) {
            return std::ranges::any_of(block->operations(), usesAddressAsValue) || std::ranges::any_of(block->upsilons(), usesAddressAsValue);
        });
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
