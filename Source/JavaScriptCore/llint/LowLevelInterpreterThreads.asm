# Copyright (C) 2026 Oven, Inc. All rights reserved.
# SPDX-License-Identifier: BSD-2-Clause

# What the interpreter does differently with useJSThreads. llint_threads_entry puts these into the opcode maps.
#
# A read loads its value and then checks that the cell's header is as it was and is not locked. A write takes the cell's
# lock, or leaves it to the slow path. The metadata is this thread's own. See docs/Threads.md.

macro threadsLoadFence()
    if ARM64
        emit "dmb ishld"
    end
end

macro threadsStoreFence()
    if ARM64
        emit "dmb ishst"
    end
end

macro threadsOp(opcodeName, opcodeStruct, fn)
    commonOp(llint_threads_%opcodeName%, traceExecution, macro (size)
        macro getImpl(fieldName, dst)
            get(size, opcodeStruct, fieldName, dst)
        end

        macro dispatchImpl()
            dispatchOp(size, opcodeName)
        end

        macro metadataImpl(dst, scratch)
            metadata(size, opcodeStruct, dst, scratch)
        end

        macro returnImpl(value)
            move value, t2
            get(size, opcodeStruct, m_dst, t1)
            storeq t2, [cfr, t1, 8]
            dispatchOp(size, opcodeName)
        end

        macro ordinaryImpl()
            size(macro () jmp _llint_%opcodeName% end, macro () jmp _llint_%opcodeName%_wide16 end, macro () jmp _llint_%opcodeName%_wide32 end, macro (jump) jump() end)
        end

        fn(size, getImpl, dispatchImpl, metadataImpl, returnImpl, ordinaryImpl)
    end)
end

# Leaves the byte as it was before in t0.
macro tryLockCell(cell, scratch, slow)
    if X86_64
        loadb JSCell::m_indexingTypeAndMisc[cell], t0
        btinz t0, CellIsLockedOrShared, slow
        move t0, scratch
        ori CellIsLocked, scratch
        batomicweakcasb t0, scratch, JSCell::m_indexingTypeAndMisc[cell], slow
    else
        addp JSCell::m_indexingTypeAndMisc, cell, t9
        loadlinkacqb [t9], t0
        btinz t0, CellIsLockedOrShared, slow
        ori CellIsLocked, t0, scratch
        storecondrelb t10, scratch, [t9]
        btinz t10, slow
        threadsStoreFence()
    end
end

macro unlockCell(cell)
    threadsStoreFence()
    storeb t0, JSCell::m_indexingTypeAndMisc[cell]
end

# The lock first: a writer that has come and gone by then has left its structure.
macro checkNotLocked(cell, slow)
    threadsLoadFence()
    btbnz JSCell::m_indexingTypeAndMisc[cell], CellIsLocked, slow
    threadsLoadFence()
end

macro loadPropertyOfStructure(cell, structureID, offset, result, slow)
    bineq structureID, JSCell::m_structureID[cell], slow
    threadsLoadFence()
    move cell, result
    loadPropertyAtVariableOffset(offset, result, result)
    checkNotLocked(cell, slow)
    bineq structureID, JSCell::m_structureID[cell], slow
end

macro checkIndexingType(cell, indexingType, scratch, slow)
    threadsLoadFence()
    loadb JSCell::m_indexingTypeAndMisc[cell], scratch
    bineq scratch, indexingType, slow
end

# The base is in t3 and the metadata in t2.
macro performGetByIDWithThreads(opcodeStruct, modeMetadataName, slow, return)
    loadb %opcodeStruct%::Metadata::%modeMetadataName%.mode[t2], t1
    bbneq t1, constexpr GetByIdMode::Default, .protoLoad
    loadi %opcodeStruct%::Metadata::%modeMetadataName%.defaultMode.structureID[t2], t5
    loadis %opcodeStruct%::Metadata::%modeMetadataName%.defaultMode.cachedOffset[t2], t1
    loadPropertyOfStructure(t3, t5, t1, t0, slow)
    return(t0)

.protoLoad:
    bbneq t1, constexpr GetByIdMode::ProtoLoad, .arrayLength
    loadi JSCell::m_structureID[t3], t5
    bineq t5, %opcodeStruct%::Metadata::%modeMetadataName%.protoLoadMode.structureID[t2], slow
    loadis %opcodeStruct%::Metadata::%modeMetadataName%.protoLoadMode.cachedOffset[t2], t1
    loadp %opcodeStruct%::Metadata::%modeMetadataName%.protoLoadMode.cachedSlot[t2], t3
    move t3, t0
    loadPropertyAtVariableOffset(t1, t0, t0)
    # Whoever changes the holder fires the watchpoint, which clears the structure ID, before it unlocks.
    checkNotLocked(t3, slow)
    bineq t5, %opcodeStruct%::Metadata::%modeMetadataName%.protoLoadMode.structureID[t2], slow
    return(t0)

.arrayLength:
    bbneq t1, constexpr GetByIdMode::ArrayLength, .unset
    loadb JSCell::m_indexingTypeAndMisc[t3], t5
    btiz t5, IsArray, slow
    btiz t5, IndexingShapeMask, slow
    threadsLoadFence()
    loadp JSObjectWithButterfly::m_butterfly[t3], t0
    loadi -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t0], t0
    checkNotLocked(t3, slow)
    bilt t0, 0, slow
    orq numberTag, t0
    return(t0)

.unset:
    loadi JSCell::m_structureID[t3], t1
    bineq t1, %opcodeStruct%::Metadata::%modeMetadataName%.unsetMode.structureID[t2], slow
    return(ValueUndefined)
end

# The object is in t0 and the index, zero-extended, in t1. Leaves the element in t3.
macro loadElementWithThreads(slow)
    loadb JSCell::m_indexingTypeAndMisc[t0], t2
    move t2, t5
    andi IndexingShapeMask | CellIsLocked, t5
    subi Int32Shape, t5
    bia t5, ContiguousShape - Int32Shape, slow
    threadsLoadFence()
    loadp JSObjectWithButterfly::m_butterfly[t0], t3
    biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], slow
    # It may be an ArrayStorage by now, whose length says nothing of its size.
    biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength[t3], slow
    threadsLoadFence()
    loadq [t3, t1, 8], t3
    bineq t5, DoubleShape - Int32Shape, .boxed
    fq2d t3, ft0
    bdnequn ft0, ft0, slow
    subq numberTag, t3
.boxed:
    btqz t3, slow
    checkIndexingType(t0, t2, t5, slow)
end

macro branchIfTypedArray(cell, scratch, target)
    loadb JSCell::m_type[cell], scratch
    subi FirstTypedArrayType, scratch
    bib scratch, NumberOfTypedArrayTypesExcludingDataView, target
end

macro threadsPrologue()
    functionPrologue()
    move cfr, a0
    cCall2(_llint_code_block_of_current_thread)
    move r0, t1
    storep t1, CodeBlock[cfr]
    prologueWithCodeBlock()
end

op(llint_threads_prologue, macro ()
    threadsPrologue()
    dispatch(0)
end)

op(llint_threads_arity_check, macro ()
    threadsPrologue()
    functionArityCheck(llint_threads_arity_check, .begin)
.begin:
    dispatch(0)
end)

macro hostCallTrampolineWithThreads(loadRealmAndFunction)
    functionPrologue()
    storep 0, CodeBlock[cfr]
    subp StackAlignment, sp
    cCall2(_llint_current_vm)
    storep r0, -PtrSize[cfr]
    storep cfr, VM::topCallFrame[r0]
    loadRealmAndFunction(a0, a2)
    move cfr, a1
    call a2, HostFunctionPtrTag
    loadp -PtrSize[cfr], t3
    move cfr, sp
    btpnz VM::m_exception[t3], .handleException
    functionEpilogue()
    ret

.handleException:
    storep cfr, VM::topCallFrame[t3]
    jmp _llint_throw_from_slow_path_trampoline
end

macro nativeCallTrampolineWithThreads(offsetOfFunction)
    hostCallTrampolineWithThreads(macro (realm, function)
        loadp Callee[cfr], realm
        loadp JSFunction::m_executableOrRareData[realm], function
        btpz function, (constexpr JSFunction::rareDataTag), .isExecutable
        loadp (FunctionRareData::m_executable - (constexpr JSFunction::rareDataTag))[function], function
    .isExecutable:
        loadp JSCallee::m_scope[realm], realm
        loadp offsetOfFunction[function], function
    end)
end

macro internalFunctionCallTrampolineWithThreads(offsetOfFunction)
    hostCallTrampolineWithThreads(macro (realm, function)
        loadp Callee[cfr], function
        loadp InternalFunction::m_globalObject[function], realm
        loadp offsetOfFunction[function], function
    end)
end

# The execution counters are in the UnlinkedCodeBlock, which all threads would be writing to.
threadsOp(op_loop_hint, OpLoopHint, macro (size, get, dispatch, metadata, return, ordinary)
    dispatch()
end)

threadsOp(op_ret, OpRet, macro (size, get, dispatch, metadata, return, ordinary)
    get(m_value, t2)
    loadConstantOrVariable(size, t2, r0)
    doReturn()
end)

macro getByIdOpWithThreads(opcodeName, opcodeStruct)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return, ordinary)
        get(m_base, t0)
        loadConstantOrVariableCell(size, t0, t3, .slow)
        metadata(t2, t1)
        performGetByIDWithThreads(opcodeStruct, m_modeMetadata, .slow, return)

    .slow:
        callSlowPath(_llint_slow_path_%opcodeName%)
        dispatch()
    end)
end

getByIdOpWithThreads(get_by_id, OpGetById)
getByIdOpWithThreads(get_length, OpGetLength)

macro getOwnPropertyOpWithThreads(opcodeName, opcodeStruct, checkKey)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return, ordinary)
        metadata(t2, t0)
        checkKey(size, get, .slow)
        get(m_base, t0)
        loadConstantOrVariableCell(size, t0, t3, .slow)
        loadi %opcodeStruct%::Metadata::m_structureID[t2], t5
        loadi %opcodeStruct%::Metadata::m_offset[t2], t1
        loadPropertyOfStructure(t3, t5, t1, t0, .slow)
        return(t0)

    .slow:
        callSlowPath(_llint_slow_path_%opcodeName%)
        dispatch()
    end)
end

getOwnPropertyOpWithThreads(get_by_id_direct, OpGetByIdDirect, macro (size, get, slow) end)

getOwnPropertyOpWithThreads(get_private_name, OpGetPrivateName, macro (size, get, slow)
    get(m_property, t1)
    loadConstantOrVariable(size, t1, t0)
    bpneq t0, OpGetPrivateName::Metadata::m_property[t2], slow
end)

# The base is in t3 and the metadata in t5, for both callbacks.
macro storeOpWithThreads(opcodeName, opcodeStruct, check, store)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return, ordinary)
        get(m_base, t0)
        loadConstantOrVariableCell(size, t0, t3, .slow)
        metadata(t5, t2)
        loadi %opcodeStruct%::Metadata::m_oldStructureID[t5], t2
        bineq t2, JSCell::m_structureID[t3], .slow
        check(size, get, .slow)

        tryLockCell(t3, t1, .slow)
        loadi %opcodeStruct%::Metadata::m_oldStructureID[t5], t2
        bineq t2, JSCell::m_structureID[t3], .unlockAndSlow
        store(size, get)
        loadi %opcodeStruct%::Metadata::m_newStructureID[t5], t1
        btiz t1, .replaced
        threadsStoreFence()
        storei t1, JSCell::m_structureID[t3]
        jmp .storedCell
    .replaced:
        btqz t2, notCellMask, .storedCell
        unlockCell(t3)
        dispatch()

    .storedCell:
        unlockCell(t3)
        writeBarrierOnOperand(size, get, m_base)
        dispatch()

    .unlockAndSlow:
        unlockCell(t3)
    .slow:
        callSlowPath(_llint_slow_path_%opcodeName%)
        dispatch()
    end)
end

# Leaves the value in t2.
macro storeCachedProperty(opcodeStruct, size, get)
    get(m_value, t1)
    loadConstantOrVariable(size, t1, t2)
    loadi %opcodeStruct%::Metadata::m_offset[t5], t1
    move t3, t6
    storePropertyAtVariableOffset(t1, t6, t2)
end

storeOpWithThreads(put_by_id, OpPutById, macro (size, get, slow)
    btiz OpPutById::Metadata::m_newStructureID[t5], .chainIsUnchanged
    loadp OpPutById::Metadata::m_structureChain[t5], t0
    btpz t0, .chainIsUnchanged
    loadp StructureChain::m_vector[t0], t0
.nextPrototype:
    structureIDToStructureWithScratch(t2, t1)
    loadq Structure::m_prototype[t2], t2
    bqeq t2, ValueNull, .chainIsUnchanged
    loadi JSCell::m_structureID[t2], t2
    bineq t2, [t0], slow
    addp 4, t0
    jmp .nextPrototype
.chainIsUnchanged:
end, macro (size, get)
    storeCachedProperty(OpPutById, size, get)
end)

storeOpWithThreads(put_private_name, OpPutPrivateName, macro (size, get, slow)
    get(m_property, t0)
    loadConstantOrVariable(size, t0, t1)
    bpneq t1, OpPutPrivateName::Metadata::m_property[t5], slow
end, macro (size, get)
    storeCachedProperty(OpPutPrivateName, size, get)
end)

storeOpWithThreads(set_private_brand, OpSetPrivateBrand, macro (size, get, slow)
    get(m_brand, t0)
    loadConstantOrVariable(size, t0, t1)
    bpneq t1, OpSetPrivateBrand::Metadata::m_brand[t5], slow
end, macro (size, get) end)

threadsOp(op_get_by_val, OpGetByVal, macro (size, get, dispatch, metadata, return, ordinary)
    get(m_base, t2)
    loadConstantOrVariableCell(size, t2, t0, .slow)
    get(m_property, t3)
    loadConstantOrVariableInt32(size, t3, t1, .slow)
    zxi2q t1, t1
    loadElementWithThreads(.noElement)
    return(t3)

.noElement:
    branchIfTypedArray(t0, t2, .typedArray)
.slow:
    callSlowPath(_llint_slow_path_get_by_val)
    dispatch()

.typedArray:
    ordinary()
end)

macro putByValOpWithThreads(opcodeName, opcodeStruct)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return, ordinary)
        get(m_base, t0)
        loadConstantOrVariableCell(size, t0, t3, .slow)
        branchIfTypedArray(t3, t0, .typedArray)
        get(m_property, t0)
        loadConstantOrVariableInt32(size, t0, t5, .slow)
        zxi2q t5, t5
        get(m_value, t0)
        loadConstantOrVariable(size, t0, t2)

        tryLockCell(t3, t1, .contended)
        move t0, t1
        andi IndexingShapeMask | CopyOnWrite, t1
        bieq t1, ContiguousShape, .store
        bineq t1, Int32Shape, .notInt32
        bqaeq t2, numberTag, .store
        jmp .unlockAndSlow
    .notInt32:
        bineq t1, DoubleShape, .unlockAndSlow
        bqb t2, numberTag, .notInteger
        ci2ds t2, ft0
        fd2q ft0, t2
        jmp .store
    .notInteger:
        btqz t2, numberTag, .unlockAndSlow
        addq numberTag, t2
        fq2d t2, ft0
        bdnequn ft0, ft0, .unlockAndSlow

    .store:
        loadp JSObjectWithButterfly::m_butterfly[t3], t1
        biaeq t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength[t1], .unlockAndSlow
        storeq t2, [t1, t5, 8]
        bib t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t1], .stored
        addi 1, t5
        storei t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t1]
    .stored:
        unlockCell(t3)
    .barrier:
        writeBarrierOnOperands(size, get, m_base, m_value)
        dispatch()

    .contended:
        push PB, PC
        move t3, a0
        move t5, a1
        move t2, a2
        cCall3(_llint_try_overwrite_element)
        pop PC, PB
        btpnz r0, .barrier
        jmp .slow

    .unlockAndSlow:
        unlockCell(t3)
    .slow:
        callSlowPath(_llint_slow_path_%opcodeName%)
        dispatch()

    .typedArray:
        ordinary()
    end)
end

putByValOpWithThreads(put_by_val, OpPutByVal)
putByValOpWithThreads(put_by_val_direct, OpPutByValDirect)

threadsOp(op_get_from_scope, OpGetFromScope, macro (size, get, dispatch, metadata, return, ordinary)
    metadata(t5, t0)
    loadb OpGetFromScope::Metadata::m_getPutInfo + GetPutInfo::m_operand[t5], t0
    loadp OpGetFromScope::Metadata::m_operand[t5], t1
    bineq t0, ClosureVar, .notClosureVar
    loadVariable(get, m_scope, t0)
    loadq JSLexicalEnvironment_variables[t0, t1, 8], t0
    return(t0)

.notClosureVar:
    bieq t0, GlobalProperty, .property
    bieq t0, GlobalPropertyWithVarInjectionChecks, .property
    ordinary()

.property:
    loadVariable(get, m_scope, t3)
    loadi OpGetFromScope::Metadata::m_structureID[t5], t2
    loadPropertyOfStructure(t3, t2, t1, t0, .slow)
    return(t0)

.slow:
    callSlowPath(_llint_slow_path_get_from_scope)
    dispatch()
end)

threadsOp(op_put_to_scope, OpPutToScope, macro (size, get, dispatch, metadata, return, ordinary)
    metadata(t5, t0)
    loadi OpPutToScope::Metadata::m_getPutInfo + GetPutInfo::m_operand[t5], t0
    andi ResolveTypeMask, t0
    bieq t0, GlobalProperty, .slow
    bieq t0, GlobalPropertyWithVarInjectionChecks, .slow
    threadsStoreFence()
    ordinary()

.slow:
    callSlowPath(_llint_slow_path_put_to_scope)
    dispatch()
end)

threadsOp(op_put_internal_field, OpPutInternalField, macro (size, get, dispatch, metadata, return, ordinary)
    threadsStoreFence()
    ordinary()
end)

threadsOp(op_put_to_arguments, OpPutToArguments, macro (size, get, dispatch, metadata, return, ordinary)
    threadsStoreFence()
    ordinary()
end)

threadsOp(op_iterator_next, OpIteratorNext, macro (size, get, dispatch, metadata, return, ordinary)
    loadVariable(get, m_next, t1)
    btqz t1, notCellMask, .notFastArray
    loadVariable(get, m_iterator, t0)
    loadp CodeBlock[cfr], t2
    loadp CodeBlock::m_vm[t2], t2
    bpneq t0, VM::m_fastArraySentinel[t2], .notFastArray
    bqb t1, numberTag, .slow
    loadVariable(get, m_iterable, t0)
    btqnz t0, notCellMask, .slow
    btbz JSCell::m_indexingTypeAndMisc[t0], IsArray, .slow
    zxi2q t1, t1
    loadElementWithThreads(.slow)
    storeVariable(get, m_value, t3, t0)
    move ValueFalse, t3
    storeVariable(get, m_done, t3, t0)
    addi 1, t1
    orq numberTag, t1
    storeVariable(get, m_next, t1, t0)
    dispatch()

.slow:
    size(macro () callSlowPath(_iterator_next_fast_array_narrow) end, macro () callSlowPath(_iterator_next_fast_array_wide16) end, macro () callSlowPath(_iterator_next_fast_array_wide32) end, macro (callOp) callOp() end)
    dispatch()

.notFastArray:
    ordinary()
end)

threadsOp(op_enumerator_get_by_val, OpEnumeratorGetByVal, macro (size, get, dispatch, metadata, return, ordinary)
    callSlowPath(_slow_path_enumerator_get_by_val)
    dispatch()
end)

threadsOp(op_enumerator_put_by_val, OpEnumeratorPutByVal, macro (size, get, dispatch, metadata, return, ordinary)
    callSlowPath(_slow_path_enumerator_put_by_val)
    dispatch()
end)

entry(llint_threads, macro ()
    macro setEntryAddresses(opcodeStruct, opcodeName)
        setEntryAddress(constexpr %opcodeStruct%::opcodeID, _llint_threads_%opcodeName%)
        setEntryAddressWide16(constexpr %opcodeStruct%::opcodeID, _llint_threads_%opcodeName%_wide16)
        setEntryAddressWide32(constexpr %opcodeStruct%::opcodeID, _llint_threads_%opcodeName%_wide32)
    end

    setEntryAddresses(OpEnumeratorGetByVal, op_enumerator_get_by_val)
    setEntryAddresses(OpEnumeratorPutByVal, op_enumerator_put_by_val)
    setEntryAddresses(OpGetById, op_get_by_id)
    setEntryAddresses(OpGetByIdDirect, op_get_by_id_direct)
    setEntryAddresses(OpGetByVal, op_get_by_val)
    setEntryAddresses(OpGetFromScope, op_get_from_scope)
    setEntryAddresses(OpGetLength, op_get_length)
    setEntryAddresses(OpGetPrivateName, op_get_private_name)
    setEntryAddresses(OpIteratorNext, op_iterator_next)
    setEntryAddresses(OpLoopHint, op_loop_hint)
    setEntryAddresses(OpPutById, op_put_by_id)
    setEntryAddresses(OpPutByVal, op_put_by_val)
    setEntryAddresses(OpPutByValDirect, op_put_by_val_direct)
    setEntryAddresses(OpPutPrivateName, op_put_private_name)
    setEntryAddresses(OpPutToScope, op_put_to_scope)
    setEntryAddresses(OpRet, op_ret)
    setEntryAddresses(OpSetPrivateBrand, op_set_private_brand)
    if ARM64
        setEntryAddresses(OpPutInternalField, op_put_internal_field)
        setEntryAddresses(OpPutToArguments, op_put_to_arguments)
    end

    setEntryAddress(constexpr llint_program_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_module_program_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_eval_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_function_for_call_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_function_for_construct_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_function_for_call_arity_check, _llint_threads_arity_check)
    setEntryAddress(constexpr llint_function_for_construct_arity_check, _llint_threads_arity_check)
end)

# A program without the bytecode interpreter still has these.
endSectionPart()
section "trampolines"

op(llint_threads_native_call_trampoline, macro ()
    nativeCallTrampolineWithThreads(NativeExecutable::m_function)
end)

op(llint_threads_native_construct_trampoline, macro ()
    nativeCallTrampolineWithThreads(NativeExecutable::m_constructor)
end)

op(llint_threads_internal_function_call_trampoline, macro ()
    internalFunctionCallTrampolineWithThreads(InternalFunction::m_functionForCall)
end)

op(llint_threads_internal_function_construct_trampoline, macro ()
    internalFunctionCallTrampolineWithThreads(InternalFunction::m_functionForConstruct)
end)

macro virtualCallTrampolineWithThreads(offsetOfJITCode, offsetOfCodeBlock, internalFunctionTrampoline)
    orderedVirtualThunkFor(offsetOfJITCode, offsetOfCodeBlock, internalFunctionTrampoline, .slowCase, threadsLoadFence)
.slowCase:
    linkFor(_llint_virtual_call)
end

op(llint_threads_virtual_call_trampoline, macro ()
    virtualCallTrampolineWithThreads(ExecutableBase::m_jitCodeForCallWithArityCheck, FunctionExecutable::m_codeBlockForCall, _llint_threads_internal_function_call_trampoline)
end)

op(llint_threads_virtual_construct_trampoline, macro ()
    virtualCallTrampolineWithThreads(ExecutableBase::m_jitCodeForConstructWithArityCheck, FunctionExecutable::m_codeBlockForConstruct, _llint_threads_internal_function_construct_trampoline)
end)

op(llint_threads_get_host_call_return_value, macro ()
    functionPrologue()
    cCall2(_llint_current_vm)
    loadq VM::encodedHostCallReturnValue[r0], r0
    functionEpilogue()
    ret
end)

entry(llint_threads_trampolines, macro ()
    setEntryAddress(constexpr llint_native_call_trampoline, _llint_threads_native_call_trampoline)
    setEntryAddress(constexpr llint_native_construct_trampoline, _llint_threads_native_construct_trampoline)
    setEntryAddress(constexpr llint_internal_function_call_trampoline, _llint_threads_internal_function_call_trampoline)
    setEntryAddress(constexpr llint_internal_function_construct_trampoline, _llint_threads_internal_function_construct_trampoline)
    setEntryAddress(constexpr llint_virtual_call_trampoline, _llint_threads_virtual_call_trampoline)
    setEntryAddress(constexpr llint_virtual_tail_call_trampoline, _llint_threads_virtual_call_trampoline)
    setEntryAddress(constexpr llint_virtual_construct_trampoline, _llint_threads_virtual_construct_trampoline)
    setEntryAddress(constexpr llint_get_host_call_return_value, _llint_threads_get_host_call_return_value)
end)

endSectionPart()
section "bytecode"
