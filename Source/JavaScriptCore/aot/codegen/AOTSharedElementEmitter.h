/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBuiltinFamilyEmitter.h"

namespace JSC { namespace AOT {

enum class SharedVector : bool;

namespace Ownership {
enum class Owned : uint8_t;
struct VectorsToTry;
}

namespace Typed {

// Operations on arrays and collections that another thread may change at any moment. Each finds out for itself what it needs to know about the storage.
class SharedElementEmitter final : public BuiltinFamilyEmitter {
public:
    explicit SharedElementEmitter(CodeGenerator& generator) : BuiltinFamilyEmitter(generator) { }

    // What these tests find out would not last. The code behind their other outcome needs nothing from them.
    static constexpr OpcodeSet testsThatFail {
        Opcode::HasArrayStorage, Opcode::HasContiguousIndex, Opcode::SortNumbers, Opcode::SortByKeys,
    };
    static constexpr OpcodeSet countsThatAreZero {
        Opcode::ArrayStorageKind, Opcode::GetObjectStorageLength, Opcode::CopyElements, Opcode::CopyElementsDown, Opcode::CountCopyableElements, Opcode::FillElements,
    };
    static constexpr OpcodeSet hints { Opcode::PrefetchElements, Opcode::ReserveArrayCapacity, Opcode::ReserveTableCapacity, Opcode::ConvertToDoubleStorage };
    static constexpr OpcodeSet opcodes = testsThatFail | countsThatAreZero | hints | OpcodeSet {
        Opcode::GetArrayLength, Opcode::SetArrayLength, Opcode::GetArrayElement, Opcode::PutArrayElement, Opcode::HasArrayElement,
        Opcode::IsElementInStorage, Opcode::GetElementInStorageOrAbsent, Opcode::GetContiguousIndex, Opcode::GetDoubleIndex, Opcode::TryPutByValDirect, Opcode::TryPutIndex,
        Opcode::AppendElement, Opcode::AppendElements, Opcode::AppendMembers, Opcode::AppendValuesOfMap, Opcode::AppendIterable, Opcode::DestructureIterable,
        Opcode::CollectionTable, Opcode::MapNext, Opcode::SetNext, Opcode::NextSetElement, Opcode::TryCopyFilledElements, Opcode::TryPutElements,
    };

    void generate(const ValueContext&);
    // Defines the value as the element, or as what the function makes where the code in line does not find it.
    void defineElement(const ValueContext&, ValueID base, ValueID position, NOESCAPE const ScopedLambda<Boxed()>& askStub);
    // False if the ordinary code of the built-in leaves the storage to an operation, or has nothing to do with any.
    bool tryGenerate(const InlineCall&);
    // These run no other code.
    Boxed findElementInLine(const ValueContext&, ValueID base);
    Integer lengthOf(const OperationContext&, CellPointer array);
    Boxed findLength(const OperationContext&, Boxed receiver);
    Condition tryStoreElement(const ValueContext&, CellPointer array);

    // A slot is not filled or emptied in one step with these two words, so they tell the keys of a compiled object only between its changes.
    enum class KeyChanges : bool { Any, Deletions };
    void leaveUnlessKeysAreSettled(CellPointer object, Word32 structureID, Word32 orderWord, LBasicBlock otherwise, KeyChanges = KeyChanges::Any);

    // The test whose load a GetSlot can share, because nothing comes between the two.
    ValueID testInFrontOfSlotRead(ValueID read) const;
    // Whether every way to this IsSlotFilled has found the slot filled, and has not stopped for other threads since.
    bool slotIsStillFilled(const ValueContext& test, const FieldAccess&);
    // Another thread may store undefined in a slot that has been found to hold its declared type. So the test loads it for the read.
    bool loadsSlotOnce(const ValueContext& testOrRead);
    // See mayLeaveSlotUnderLock().
    bool slotMayBeEmptiedUnderLock(const Operation& access, LayoutSetID receivers);
    bool testKeepsWordForRead(ValueID test);
    bool failsOnceSlotsAreEmptiedUnderLock(ValueID test);
    // The object is known to have one of the layouts, if any are given.
    Condition emptyingSlotStopsThreads(CellPointer, LayoutSetID = { });
    void checkSlotStaysFilled(const ValueContext& access);
    void checkHeaderIsNotTrustedAlone(const ValueContext&, unsigned firstMachineOperation);
    void keepSlotLoadedByTest(const ValueContext& test, Operand);
    std::optional<Operand> slotLoadedByTestOf(const ValueContext& read);
    void checkSlotIsLoadedOnce(const ValueContext& testOrRead, unsigned firstMachineOperation);

    // These fail the build unless the code of a shared operation is safe in what it does with arrays and collections.
    void checkLoads(const OperationContext&, unsigned firstMachineOperation);
    void checkCall(const OperationContext&, StubKey, std::optional<AOT::Entry> = std::nullopt);

    // Whether every way here has just made the object, and has done no more than fill it.
    bool isUnpublishedAt(const OperationContext&, ValueID object) const;
    // Nothing unless it is a call of Object.assign() with such a target, or a shared one with several sources. It changes the arguments to those that are left for the function.
    std::optional<Boxed> tryAssignSourceBySource(const ValueContext& call, BuiltinID called, std::span<Boxed> arguments, NOESCAPE const ScopedLambda<Boxed()>& callFunction);
    // For the forms of Atomics that take an object and a key. Nothing if it has no stub for that call.
    std::optional<Boxed> tryCallAtomics(const ValueContext&, BuiltinID, std::span<const Boxed> arguments, NOESCAPE const ScopedLambda<Boxed()>& callFunction);
    // That of the VM.
    void didReachSynchronizationPoint();
    // Also a synchronization point.
    void didSynchronizeWithOtherThreads();

    bool sharesRegExpMadeBy(const OperationContext&) const;
    // For a RegExp that the program has not been given.
    void setRegExpIsShared(CellPointer unseen, bool);
    CellPointer markRegExpIfShared(const OperationContext&, CellPointer created);
    Boxed loadRecentLastIndexOrElse(Boxed receiver, LBasicBlock otherwise);
    void storeRecentLastIndexOrElse(Boxed receiver, Boxed number, LBasicBlock otherwise);
    Boxed loadLastIndexForMatchOrElse(CellPointer regExpObject, LBasicBlock otherwise);
    void storeLastIndexBehindMatch(CellPointer regExpObject, Boxed number);

    // AOTStubsOwnership.h. Each goes on in a new block if the cell is not the thread's, and has ended the section by then.
    bool hasFormOfOwner(const OperationContext&);
    void asOwner(CellPointer, Ownership::Owned, LBasicBlock done, NOESCAPE const ScopedLambda<void(LBasicBlock givesUp)>&, std::optional<CellPointer> alsoOwned = std::nullopt);
    void storeElement(const ValueContext&, ValueID base, ValueID position, ValueID stored, NOESCAPE const ScopedLambda<void(Boxed)>& otherwise);

private:
    using VectorsToTry = Ownership::VectorsToTry;

    ValueID receiverThatAloneGetsPattern(ValueID) const;
    void askForTagOf(const OperationContext&, CellPointer, bool writes);
    template<typename Emit> LValue inSectionOfOwner(Ownership::Owned, std::span<const LValue> arrayAndOperands, LBasicBlock otherwise, Emit);
    void endSection();
    VectorsToTry vectorsThatTake(const OperationContext&, std::span<const ValueID>);
    Integer appendOrElse(CellPointer array, VectorsToTry, std::span<const Boxed>, LBasicBlock otherwise);
    void storeElementOrElse(const ValueContext&, ValueID base, ValueID position, VectorsToTry, LValue word, LBasicBlock otherwise);
    void tryWithRawDouble(ValueID stored, NOESCAPE const ScopedLambda<void(LValue word, LBasicBlock needsBox)>&);
    Boxed pop(const OperationContext&, CellPointer array);

    bool readsInLine(const OperationContext&);
    bool readsElementInLine(const ValueContext&, ValueID base, ValueID position);
    std::pair<CellPointer, Integer> cellAndIndexOrElse(const ValueContext&, ValueID base, ValueID position, LBasicBlock otherwise);
    LValue loadElementOrElse(SharedVector, std::pair<CellPointer, Integer>, LBasicBlock otherwise, bool isRare);
    Boxed tableOf(const ValueContext&);
    template<typename Emit> LValue loadWithoutLock(std::initializer_list<LValue> operands, LBasicBlock otherwise, bool isRare, Emit);
    Boxed positionOf(const ValueContext&);
    Boxed storedValue(const OperationContext&, ValueID);
    Boxed findElement(const ValueContext&, ValueID base);
    Boxed resultInBuffer(Pointer buffer, unsigned index);
    void defineAnswer(const ValueContext&, Condition);
    void defineElement(const ValueContext&, Boxed);
    ValueID readRightBehindLength(const ValueContext&);
    void generateLength(const ValueContext&);
    void generateRead(const ValueContext&);
    void generateStep(const ValueContext&);
    void reserveTableCapacity(const ValueContext&);
    bool tryAppendUnderOneLock(const ValueContext&);
    void generateDestructuring(const ValueContext&);
    void generatePush(const InlineCall&);
    void leaveToFunction(const InlineCall&);
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
