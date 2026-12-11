/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTOperationEmitter.h"

namespace JSC { namespace AOT { namespace Typed {

class RecordListEmitter final : public OperationEmitter {
public:
    explicit RecordListEmitter(CodeGenerator& generator)
        : OperationEmitter(generator)
    {
    }

    void generateEncodeRecordField(const ValueContext&);
    void generateDecodeRecordField(const ValueContext&);
    void generateNewRecordList(const ValueContext&);
    void generateCheckRecordListOwner(const ValueContext&);
    void generateCountRecords(const ValueContext&);
    void generateHasRecordsInPlace(const ValueContext&);
    void generateGetRecordListLength(const ValueContext&);
    void generateGetRecordWord(const ValueContext&);
    void generatePutRecord(const ValueContext&);
    void generateOverwriteRecord(const ValueContext&);
    void generateAppendRecord(const ValueContext&);
    void generateRemoveRecords(const ValueContext&);
    void generatePrefetchField(const ValueContext&);

private:
    using Words = Vector<Boxed, 4>;

    unsigned strideOf(const ValueContext&) const;
    Type typeOfField(LayoutID, uint32_t field);
    Boxed box(const ValueContext&, ValueID);
    Words wordsOf(const ValueContext&);
    Integer countOf(const ValueContext&);
    CellPointer listOf(const ValueContext&);
    Integer indexOrElse(const ValueContext&, LBasicBlock isNoIndex);
    Integer indexInside(const ValueContext&, Pointer storage);
    Integer sizeOf(Pointer storage);
    Integer recordsIn(Integer size, unsigned stride);
    TypedPointer addressOfWord(Pointer storage, Integer first, int field);
    TypedPointer addressOfOwner(CellPointer list);
    LValue currentOwner();
    void storeWords( Pointer storage, Integer first, const Words&);
    void barrierAfterWords(const ValueContext&, CellPointer list, const Words&);
    Integer callPut(const ValueContext&, CellPointer list, Boxed key, const Words&, bool isRare);
    void defineAs(const ValueContext&, Operand);

    // Of lists that may be shared. Storage that has been replaced keeps the records that it had.
    HashMap<LValue, LValue> m_storagesOfCounts;
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
