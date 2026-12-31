# Copyright (C) 2026 Oven, Inc. All rights reserved.
# SPDX-License-Identifier: BSD-2-Clause

# What the interpreter does differently with useJSThreads. llint_threads_entry puts these into the opcode maps.
#
# A read loads its value and then checks that the cell's header is as it was and is not locked. A write takes the cell's
# lock, or leaves it to the slow path. The metadata is this thread's own. See docs/Threads.md.
#
# The execution counters and the profiles of arithmetic are in the UnlinkedCodeBlock, which threads share, so no handler that
# keeps writing them may run. Profiles are only kept where a JIT takes over, by the handlers of llint_threads_jit_entry.

const VMCellSpace = constexpr (OBJECT_OFFSETOF(VM, heap) + OBJECT_OFFSETOF(Heap, cellSpace))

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

# Loads through the pointer come after the load that gave the value.
macro dependOn(value, pointer)
    if ARM64
        xorq value, value, t9
        addp t9, pointer
    end
end

macro threadsOp(opcodeName, opcodeStruct, fn)
    aotOpAtLabel(llint_threads_%opcodeName%, opcodeName, opcodeStruct, fn)
end

macro threadsJITOp(opcodeName, opcodeStruct, fn)
    aotOpAtLabel(llint_threads_%opcodeName%_for_jit, opcodeName, opcodeStruct, fn)
end

# Makes both handlers. The one for the JIT runs profileOperands first, and profiles what it returns.
macro threadsOpWithProfiles(opcodeName, opcodeStruct, profileOperands, fn)
    threadsOp(opcodeName, opcodeStruct, fn)
    threadsJITOp(opcodeName, opcodeStruct, macro (size, get, dispatch, metadata, return)
        profileOperands(size, opcodeStruct, get, metadata)
        fn(size, get, dispatch, metadata, macro (value)
            move value, t0
            jmp .profileResult
        end)

    .profileResult:
        valueProfile(size, opcodeStruct, m_valueProfile, t0, t1)
        return(t0)
    end)
end

macro profileNoOperand(size, opcodeStruct, get, metadata)
end

# Leaves the base in t0.
macro profileBase(size, opcodeStruct, get, metadata)
    get(m_base, t1)
    loadConstantOrVariableCell(size, t1, t0, .notCell)
    metadata(t2, t1)
    arrayProfile(%opcodeStruct%::Metadata::m_arrayProfile, t0, t2, t1)
.notCell:
end

# The byte has to be what is in t0, without the lock's bits. That stays there for unlockCell().
# Only C++ locks a cell whose tag is AOT::Ownership::SharedRead or above, unless that is the tag which the VM has for the JIT.
macro tryLockCell(cell, scratch, loadVM, slow)
    if X86_64
        loadi JSCell::m_indexingTypeAndMisc[cell], scratch
        bib scratch, 0x05000000, .mayLock
        loadVM(scratch)
        loadi VM::m_ownership + AOT::OwnershipWords::tag[scratch], scratch
        btiz scratch, slow
        lshifti 24, scratch
        ori scratch, t0
        loadi JSCell::m_indexingTypeAndMisc[cell], scratch
        andi 0xffffff, scratch
    .mayLock:
        andi ~0xff, scratch
        ori scratch, t0
        leai CellIsLocked[t0], scratch
        batomicweakcasi t0, scratch, JSCell::m_indexingTypeAndMisc[cell], slow
        andi 0xff, t0
    else
        addp JSCell::m_indexingTypeAndMisc, cell, t9
        loadb JSCell::m_cellState[cell], t10
        bib t10, 5, .haveState
        loadVM(t10)
        loadi VM::m_ownership + AOT::OwnershipWords::tag[t10], t10
    .haveState:
        lshifti 24, t10
        loadlinkacqi [t9], scratch
        xori scratch, t10
        btinz t10, 0xff000000, slow
        move scratch, t10
        andi 0xff, t10
        bineq t10, t0, slow
        ori CellIsLocked, scratch
        storecondreli t10, scratch, [t9]
        btinz t10, slow
        threadsStoreFence()
    end
end

# On ARM64 the loads under the lock are ordered by the branches on their values.
macro unlockCell(cell)
    threadsStoreFence()
    storeb t0, JSCell::m_indexingTypeAndMisc[cell]
end

macro loadCurrentVM(vm)
    loadp CodeBlock[cfr], vm
    loadp CodeBlock::m_vm[vm], vm
end

# The cell is in t3. Has no fence unless the collector is marking.
macro writeBarrierAndDispatch(dispatch)
    loadCurrentVM(t1)
    loadb JSCell::m_cellState[t3], t0
    bibeq t0, (constexpr (VM::offsetOfHeapBarrierThreshold()))[t1], .mayNeedBarrier
.done:
    dispatch()

.mayNeedBarrier:
    writeBarrierOnCellWithReload(t3, macro () end)
    jmp .done
end

# The value has been loaded from where that structure has it. It may have been made under the lock, so what it points to is read
# after the header.
macro validateProperty(cell, structureID, value, slow)
    btqz value, slow
    dependOn(value, cell)
    if ARM64
        loadq [cell], t9
        btqnz t9, CellIsLocked * 0x100000000, slow
        bineq t9, structureID, slow
        dependOn(t9, value)
    else
        # The lock first: a writer that has come and gone by then has left its structure.
        btbnz JSCell::m_indexingTypeAndMisc[cell], CellIsLocked, slow
        bineq structureID, JSCell::m_structureID[cell], slow
    end
end

# The structure ID has been loaded from the cell.
macro loadPropertyOfStructure(cell, structureID, offset, result, slow)
    dependOn(structureID, cell)
    move cell, result
    loadPropertyAtVariableOffset(offset, result, result)
    validateProperty(cell, structureID, result, slow)
end

# The base is in t3 and the metadata in t2, as they are at otherStructure. The cache is in its default mode: see LLIntThreads.h.
macro performGetByIDWithThreads(opcodeStruct, modeMetadataName, otherStructure, slow, return)
    loadi JSCell::m_structureID[t3], t5
    bineq t5, %opcodeStruct%::Metadata::%modeMetadataName%.defaultMode.structureID[t2], otherStructure
    # With padding1 above it.
    loadq %opcodeStruct%::Metadata::%modeMetadataName%.defaultMode.cachedOffset[t2], t1
    bqaeq t1, firstOutOfLineOffset, .notInBase
    dependOn(t5, t3)
    loadq sizeof JSObjectWithButterfly[t3, t1, 8], t0
    validateProperty(t3, t5, t0, slow)
    return(t0)

.notInBase:
    loadi %opcodeStruct%::Metadata::%modeMetadataName%.defaultMode.padding1[t2], t0
    btiz t0, .haveHolder
    structureIDToStructureWithScratch(t5, t3)
    loadq Structure::m_prototype[t5], t3
    loadi JSCell::m_structureID[t3], t5
    bineq t5, t0, slow
    zxi2q t1, t1
.haveHolder:
    loadPropertyOfStructure(t3, t5, t1, t0, slow)
    return(t0)
end

# In place of performGetByIDHelper().
macro performGetByIDWithThreadsAndProfile(opcodeStruct, modeMetadataName, valueProfileName, slow, size, return)
    performGetByIDWithThreads(opcodeStruct, modeMetadataName, slow, slow, macro (value)
        valueProfile(size, opcodeStruct, valueProfileName, value, t2)
        return(value)
    end)
end

macro checkIndexingType(cell, indexingType, scratch, slow)
    loadb JSCell::m_indexingTypeAndMisc[cell], scratch
    bineq scratch, indexingType, slow
end

# The object is in t0. Leaves its indexing byte in t2, its shape less the first one in t5, and in t3 a butterfly of that shape
# whose header stays where it is.
macro loadButterflyWithThreads(firstShape, slow)
    loadb JSCell::m_indexingTypeAndMisc[t0], t2
    move t2, t5
    andi IndexingShapeMask | CellIsLocked, t5
    subi firstShape, t5
    bia t5, ContiguousShape - firstShape, slow
    dependOn(t2, t0)
    loadp JSObjectWithButterfly::m_butterfly[t0], t3
    dependOn(t3, t0)
    checkIndexingType(t0, t2, t6, slow)
    dependOn(t6, t0)
    # JSObject::elementsMayMove()
    btbnz JSCell::m_flags[t0], constexpr TypeInfoPerCellBit, slow
end

# The object is in t0 and the index, extended, in t1. Leaves the element in t3.
macro loadElementWithThreads(slow)
    loadButterflyWithThreads(Int32Shape, slow)
    if ARM64
        loadi -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], t6
        biaeq t1, t6, slow
        dependOn(t6, t3)
    else
        biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], slow
    end
    move t3, t6
    loadq [t3, t1, 8], t3
    bineq t5, DoubleShape - Int32Shape, .boxed
    fq2d t3, ft0
    bdnequn ft0, ft0, slow
    subq numberTag, t3
.boxed:
    btqz t3, slow
    dependOn(t3, t0)
    checkIndexingType(t0, t2, t5, slow)
    dependOn(t5, t3)
    dependOn(t5, t6)
    biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t6], slow
end

# A butterfly whose header moves is read under the lock. The cell is in t0, and t1 is kept. `read` gets the butterfly in t3 and
# the shape less Int32Shape in t5. It leaves a value in t3, or goes to the label.
macro readMovingButterfly(slow, read)
    move t0, t6
    loadb JSCell::m_indexingTypeAndMisc[t6], t0
    move t0, t5
    andi IndexingShapeMask | CellIsLocked, t5
    subi Int32Shape, t5
    bia t5, SlowPutArrayStorageShape - Int32Shape, slow
    bia t5, ContiguousShape - Int32Shape, .moves
    btbz JSCell::m_flags[t6], constexpr TypeInfoPerCellBit, slow
.moves:
    btinz t0, CellIsLockedOrShared, .shared
    tryLockCell(t6, t2, loadCurrentVM, slow)
    jmp .isHeld

.noValue:
    move 0, t3
    jmp .leave

.leaveSlot:
    storep 0, [t7]
    jmp .done

.shared:
    loadCurrentVM(t7)
    loadp (constexpr (VM::offsetOfSlotOfMachineCode()))[t7], t7
    leap JSCell::m_indexingTypeAndMisc[t6], t2
    storep t2, [t7]
    fence
    checkIndexingType(t6, t0, t2, .noValue)
    dependOn(t2, t6)
.isHeld:
    loadp JSObjectWithButterfly::m_butterfly[t6], t3
    read(.noValue)
.leave:
    threadsLoadFence()
    btinz t0, CellIsLockedOrShared, .leaveSlot
    unlockCell(t6)
.done:
    btqz t3, slow
end

# Like loadElementWithThreads().
macro loadMovingElement(slow)
    readMovingButterfly(slow, macro (noValue)
        biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], noValue
        bibeq t5, ContiguousShape - Int32Shape, .haveVector
        biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength[t3], noValue
        addp ArrayStorage::m_vector, t3
    .haveVector:
        loadq [t3, t1, 8], t3
        bineq t5, DoubleShape - Int32Shape, .boxed
        fq2d t3, ft0
        bdnequn ft0, ft0, noValue
        subq numberTag, t3
    .boxed:
    end)
end

# Calls a function that neither throws nor allocates.
macro callLeaf(function)
    push PB, PC
    cCall4(function)
    pop PC, PB
end

# virtualThunkFor(). Leaves the entry point in t1 and the CodeBlock in t5.
macro loadCodeOfFunction(function, slow)
    bbneq JSCell::m_type[function], JSFunctionType, slow
    loadp JSFunction::m_executableOrRareData[function], t6
    btpz t6, (constexpr JSFunction::rareDataTag), .isExecutable
    loadp (FunctionRareData::m_executable - (constexpr JSFunction::rareDataTag))[t6], t6
.isExecutable:
    loadp ExecutableBase::m_jitCodeForCallWithArityCheck[t6], t1
    btpz t1, slow
    move 0, t5
    bbneq JSCell::m_type[t6], FunctionExecutableType, .haveCodeBlock
    dependOn(t1, t6)
    loadp FunctionExecutable::m_codeBlockForCall[t6], t5
.haveCodeBlock:
end

# The function is in t0. Its frame lies behind this one.
macro callAccessor(size, get, frameSize, argumentCountIncludingThis, storeArguments, slow)
    loadCodeOfFunction(t0, slow)
    get(m_base, t3)
    loadConstantOrVariable(size, t3, t2)
    storePC()
    subp frameSize - CallerFrameAndPCSize, sp
    storep t5, CodeBlock - CallerFrameAndPCSize[sp]
    storep t0, Callee - CallerFrameAndPCSize[sp]
    storei argumentCountIncludingThis, ArgumentCountIncludingThis + LowWordOffset - CallerFrameAndPCSize[sp]
    storeq t2, ThisArgumentOffset - CallerFrameAndPCSize[sp]
    storeArguments()
    call t1, JSEntryPtrTag
    restoreStackPointer()
    loadPC()
end

# r0 has what PropertyCacheOfThread::tryGet() returns.
macro returnValueOrCallGetter(size, get, return, slow)
    btqz r0, slow
    btqnz r0, notCellMask, .haveValue
    bbeq JSCell::m_type[r0], constexpr GetterSetterType, .getter
.haveValue:
    return(r0)

.getter:
    loadp (constexpr (GetterSetter::offsetOfGetter()))[r0], t0
    callAccessor(size, get, FrameSizeForGetter, 1, macro () end, slow)
    return(r0)
end

macro swapInCodeBlockOfThread(codeBlock)
    move cfr, a0
    cCall2(_llint_code_block_of_current_thread)
    move r0, codeBlock
    storep codeBlock, CodeBlock[cfr]
end

macro threadsPrologue()
    functionPrologue()
    swapInCodeBlockOfThread(t1)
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

# These clear the whole frame, like the ones above.
beginSigningLinkRegister
op(llint_threads_function_prologue, macro ()
    functionPrologueAndEnter(_llint_threads_prologue, aotArityIsNotChecked, swapInCodeBlockOfThread, CodeBlock::m_numCalleeLocals)
end)

op(llint_threads_function_arity_check, macro ()
    functionPrologueAndEnter(_llint_threads_arity_check, aotArityIsChecked, swapInCodeBlockOfThread, CodeBlock::m_numCalleeLocals)
end)
endSigningLinkRegister

# With the JIT, these are what an executable points to while it has code. They go on to the code of this VM, whatever its tier.
macro threadsJITPrologue(enterCodeOfThread)
    functionPrologue()
    move cfr, a0
    cCall2(enterCodeOfThread)
    btpz r0, .interpret
    functionEpilogue()
    untagReturnAddress sp
    jmp r0, JSEntryPtrTag
.interpret:
    loadp CodeBlock[cfr], t1
    prologueWithCodeBlock()
end

op(llint_threads_jit_prologue, macro ()
    threadsJITPrologue(_llint_enter_code_of_thread)
    dispatch(0)
end)

macro threadsJITFunctionPrologues(kind, profileArgSkip)
    op(llint_threads_jit_%kind%_prologue, macro ()
        threadsJITPrologue(_llint_enter_code_of_thread)
        functionInitialization(profileArgSkip)
        dispatch(0)
    end)

    op(llint_threads_jit_%kind%_arity_check, macro ()
        threadsJITPrologue(_llint_enter_code_of_thread_with_arity_check)
        functionArityCheck(llint_threads_jit_%kind%_arity_check, .begin)
    .begin:
        functionInitialization(profileArgSkip)
        dispatch(0)
    end)
end

threadsJITFunctionPrologues(for_call, 0)
threadsJITFunctionPrologues(for_construct, 1)

threadsOp(op_loop_hint, OpLoopHint, macro (size, get, dispatch, metadata, return)
    loadp CodeBlock[cfr], t0
    loadp CodeBlock::m_rareData[t0], t0
    baddis 1, (CodeBlock::RareData::m_llintExecuteCounter + BaselineExecutionCounter::m_counter)[t0], .continue
    storePC()
    prepareStateForCCall()
    move cfr, a0
    move PC, a1
    cCall2(_llint_loop_osr)
    if JIT
        btpz r0, .recover
        move r1, sp
        loadBaselineJITConstantPool()
        jmp r0, JSEntryPtrTag
    .recover:
    end
    loadPC()
.continue:
    dispatch()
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

threadsOp(op_construct, OpConstruct, macro (size, get, dispatch, metadata, return)
    aotRegularCall(threads_op_construct, OpConstruct, size, get, macro () return(r0) end)
end)

# The ordinary handler, but for its execution counter.
threadsJITOp(op_tail_call, OpTailCall, macro (size, get, dispatch, metadata, return)
    metadata(t5, t0)
    callHelper(threads_jit_op_tail_call, OpTailCall, dispatchAfterTailCall, m_valueProfile, m_dst, prepareForTailCall, invokeForTailCall, prepareForSlowTailCall, prepareCallSiteForTailCall, size, dispatch, metadata,
        macro (dst) get(m_callee, dst) end,
        macro (dst) getu(size, OpTailCall, m_argv, dst) end,
        macro (dst) getu(size, OpTailCall, m_argc, dst) end)
end)

threadsOp(op_tail_call_varargs, OpTailCallVarargs, macro (size, get, dispatch, metadata, return)
    doCallVarargs(threads_op_tail_call_varargs, size, get, OpTailCallVarargs, m_valueProfile, m_dst, dispatch, metadata, _llint_slow_path_size_frame_for_varargs, _llint_slow_path_tail_call_varargs, prepareForTailCall, invokeForTailCall, prepareForSlowTailCall, dispatchAfterTailCall)
end)

threadsOp(op_to_this, OpToThis, macro (size, get, dispatch, metadata, return)
    loadVariable(get, m_srcDst, t0)
    btqnz t0, notCellMask, .other
    bbneq JSCell::m_type[t0], FinalObjectType, .other
    dispatch()

.other:
    jumpToOrdinaryHandler(size, aot_op_to_this)
end)

macro loadOperands(size, get)
    get(m_lhs, t2)
    get(m_rhs, t3)
    loadConstantOrVariable(size, t2, t0)
    loadConstantOrVariable(size, t3, t1)
end

macro convertOperandsToDoubles(slow)
    btqz t0, numberTag, slow
    btqz t1, numberTag, slow
    numberToDouble(t0, ft0)
    numberToDouble(t1, ft1)
end

macro returnDouble(value, return)
    fd2q value, t0
    subq numberTag, t0
    return(t0)
end

threadsOp(op_add, OpAdd, macro (size, get, dispatch, metadata, return)
    loadOperands(size, get)
    bqb t0, numberTag, .notInt32
    bqb t1, numberTag, .notInt32
    move t0, t2
    baddio t1, t2, .notInt32
    orq numberTag, t2
    return(t2)

.notInt32:
    convertOperandsToDoubles(.slow)
    addd ft1, ft0
    returnDouble(ft0, return)

.slow:
    callSlowPath(_llint_slow_path_aot_add_number_to_string)
    dispatch()
end)

threadsOp(op_div, OpDiv, macro (size, get, dispatch, metadata, return)
    loadOperands(size, get)
    convertOperandsToDoubles(.slow)
    divd ft1, ft0
    bcd2i ft0, t0, .notInt32
    orq numberTag, t0
    return(t0)

.notInt32:
    fd2q ft0, t0
    btqz t0, .zero
    subq numberTag, t0
    return(t0)

.zero:
    return(numberTag)

.slow:
    callSlowPath(_slow_path_div)
    dispatch()
end)

threadsOp(op_dec, OpDec, macro (size, get, dispatch, metadata, return)
    get(m_srcDst, t0)
    loadq [cfr, t0, 8], t1
    bqb t1, numberTag, .slow
    bsubio 1, t1, .slow
    orq numberTag, t1
    storeq t1, [cfr, t0, 8]
    dispatch()

.slow:
    callSlowPath(_slow_path_dec)
    dispatch()
end)

# The number is in t0.
macro unaryNumberOpWithThreads(opcodeName, opcodeStruct, operation)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        get(m_operand, t1)
        loadConstantOrVariable(size, t1, t0)
        btqz t0, numberTag, .slow
        operation(return, .slow)

    .slow:
        callSlowPath(_slow_path_%opcodeName%)
        dispatch()
    end)
end

unaryNumberOpWithThreads(to_number, OpToNumber, macro (return, slow) return(t0) end)
unaryNumberOpWithThreads(to_numeric, OpToNumeric, macro (return, slow) return(t0) end)
unaryNumberOpWithThreads(negate, OpNegate, macro (return, slow)
    bqb t0, numberTag, .notInt32
    btiz t0, 0x7fffffff, slow
    negi t0
    orq numberTag, t0
    return(t0)

.notInt32:
    xorq 0x8000000000000000, t0
    return(t0)
end)

# Threads share the profile, so it is written only if it lacks one of the bits. Changes t2, t3 and t5.
macro addToArithProfile(size, opcodeStruct, offsetOfStorage, offsetOfBits, bits)
    getu(size, opcodeStruct, m_profileIndex, t5)
    loadp CodeBlock[cfr], t2
    loadp CodeBlock::m_unlinkedCode[t2], t2
    loadp offsetOfStorage[t2], t2
    leap [t2, t5, 2], t2
    loadh offsetOfBits[t2], t5
    move bits, t3
    ori t5, t3
    bieq t3, t5, .hasBits
    storeh t3, offsetOfBits[t2]
.hasBits:
end

macro addToUnaryArithProfile(size, opcodeStruct, bits)
    addToArithProfile(size, opcodeStruct, UnlinkedCodeBlock::m_unaryArithProfiles + UnaryArithProfileFixedVector::m_storage, (constexpr (UnaryArithProfileFixedVector::Storage::offsetOfData())) + UnaryArithProfile::m_bits, bits)
end

macro addToBinaryArithProfile(size, opcodeStruct, bits)
    addToArithProfile(size, opcodeStruct, UnlinkedCodeBlock::m_binaryArithProfiles + BinaryArithProfileFixedVector::m_storage, (constexpr (BinaryArithProfileFixedVector::Storage::offsetOfData())) + BinaryArithProfile::m_bits, bits)
end

# For the operands in t0 and t1, if they are numbers of which one is no int32.
macro loadBitsOfMixedOperands(bits)
    move ArithProfileIntNumber, bits
    bqaeq t0, numberTag, .haveBits
    move ArithProfileNumberInt, bits
    bqaeq t1, numberTag, .haveBits
    move ArithProfileNumberNumber, bits
.haveBits:
end

# Like the ordinary handlers, these leave it to the slow path to profile a result, and so all that overflows.
macro binaryNumberOpForJIT(opcodeName, opcodeStruct, int32Operation, doubleOperation)
    threadsJITOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        loadOperands(size, get)
        bqb t0, numberTag, .notInt32
        bqb t1, numberTag, .notInt32
        int32Operation(.slow)
        orq numberTag, t0
        move ArithProfileIntInt, t3
    .profile:
        addToBinaryArithProfile(size, opcodeStruct, t3)
        return(t0)

    .notInt32:
        loadBitsOfMixedOperands(t3)
        convertOperandsToDoubles(.slow)
        doubleOperation()
        fd2q ft0, t0
        subq numberTag, t0
        jmp .profile

    .slow:
        callSlowPath(_slow_path_%opcodeName%)
        dispatch()
    end)
end

binaryNumberOpForJIT(add, OpAdd, macro (slow) baddio t1, t0, slow end, macro () addd ft1, ft0 end)
binaryNumberOpForJIT(sub, OpSub, macro (slow) bsubio t1, t0, slow end, macro () subd ft1, ft0 end)
binaryNumberOpForJIT(mul, OpMul, macro (slow)
    move t0, t2
    ori t1, t2
    bmulio t1, t0, slow
    btinz t0, .isNoNegativeZero
    bilt t2, 0, slow
.isNoNegativeZero:
end, macro () muld ft1, ft0 end)

if X86_64
    binaryNumberOpForJIT(div, OpDiv, macro (slow) jmp slow end, macro () divd ft1, ft0 end)
end

macro bitOpForJIT(opcodeName, opcodeStruct)
    threadsJITOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        loadOperands(size, get)
        bqb t0, numberTag, .notInt32
        bqb t1, numberTag, .notInt32
    .operate:
        jumpToOrdinaryHandler(size, aot_op_%opcodeName%)

    .notInt32:
        btqz t0, numberTag, .operate
        btqz t1, numberTag, .operate
        loadBitsOfMixedOperands(t3)
        addToBinaryArithProfile(size, opcodeStruct, t3)
        jmp .operate
    end)
end

bitOpForJIT(bitand, OpBitand)
bitOpForJIT(bitor, OpBitor)
bitOpForJIT(bitxor, OpBitxor)
bitOpForJIT(lshift, OpLshift)
bitOpForJIT(rshift, OpRshift)

macro preOpForJIT(opcodeName, opcodeStruct, int32Operation)
    threadsJITOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        get(m_srcDst, t0)
        loadq [cfr, t0, 8], t1
        bqb t1, numberTag, .slow
        int32Operation(.slow)
        orq numberTag, t1
        storeq t1, [cfr, t0, 8]
        addToUnaryArithProfile(size, opcodeStruct, ArithProfileInt)
        dispatch()

    .slow:
        callSlowPath(_slow_path_%opcodeName%)
        dispatch()
    end)
end

preOpForJIT(inc, OpInc, macro (slow) baddio 1, t1, slow end)
preOpForJIT(dec, OpDec, macro (slow) bsubio 1, t1, slow end)

macro unaryNumberOpForJIT(opcodeName, opcodeStruct, bitsOfInt32)
    threadsJITOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        get(m_operand, t1)
        loadConstantOrVariable(size, t1, t0)
        move bitsOfInt32, t3
        bqaeq t0, numberTag, .profile
        btqz t0, numberTag, .operate
        move ArithProfileNumber, t3
    .profile:
        addToUnaryArithProfile(size, opcodeStruct, t3)
    .operate:
        jumpToOrdinaryHandler(size, threads_op_%opcodeName%)
    end)
end

unaryNumberOpForJIT(to_number, OpToNumber, 0)
unaryNumberOpForJIT(to_numeric, OpToNumeric, 0)
unaryNumberOpForJIT(negate, OpNegate, ArithProfileInt)

# VM::mutatorFence(). C++ counts on it when it stores a value where threads read without a lock.
macro fenceAfterAllocationWithThreads(scratch)
    threadsStoreFence()
end

# JSFinalObject::create() with the structure in t2. The allocator in a constructor's profile may be another thread's.
macro createObjectWithThreads(return, slow)
    loadb (constexpr (Structure::inlineCapacityOffset()))[t2], t5
    # MarkedSpace::sizeClassToIndex()
    move t5, t3
    lshifti 3, t3
    addi sizeof JSObjectWithButterfly + 15, t3
    urshifti 4, t3
    loadCurrentVM(t1)
    loadp VMCellSpace + (constexpr (CompleteSubspace::offsetOfAllocatorForSizeStep()))[t1, t3, PtrSize], t1
    btpz t1, slow
    allocateCell(t1, t0, t3, slow)
    storei t2, JSCell::m_structureID[t0]
    loadi StructureTypeInfoBlob[t2], t3
    storei t3, JSCell::m_indexingTypeAndMisc[t0]
.clearPropertyOrButterfly:
    storeq 0, JSObjectWithButterfly::m_butterfly[t0, t5, 8]
    subi 1, t5
    bigteq t5, 0, .clearPropertyOrButterfly
    fenceAfterAllocationWithThreads(t3)
    return(t0)
end

threadsOp(op_new_object, OpNewObject, macro (size, get, dispatch, metadata, return)
    metadata(t5, t0)
    loadp OpNewObject::Metadata::m_objectAllocationProfile.m_structure[t5], t2
    createObjectWithThreads(return, .slow)

.slow:
    callSlowPath(_llint_slow_path_new_object)
    dispatch()
end)

threadsOp(op_create_this, OpCreateThis, macro (size, get, dispatch, metadata, return)
    loadVariable(get, m_callee, t0)
    bbneq JSCell::m_type[t0], JSFunctionType, .slow
    loadp JSFunction::m_executableOrRareData[t0], t0
    btpz t0, (constexpr JSFunction::rareDataTag), .slow
    loadp (FunctionRareData::m_objectAllocationProfile.m_structure - (constexpr JSFunction::rareDataTag))[t0], t2
    btpz t2, .slow
    btqz Structure::m_prototype[t2], .slow
    createObjectWithThreads(return, .slow)

.slow:
    callSlowPath(_slow_path_create_this)
    dispatch()
end)

threadsJITOp(op_create_this, OpCreateThis, macro (size, get, dispatch, metadata, return)
    metadata(t2, t0)
    loadp OpCreateThis::Metadata::m_cachedCallee[t2], t2
    loadVariable(get, m_callee, t0)
    bpeq t0, t2, .isProfiled
    bpeq t2, SeenMultipleCalleeObjects, .isProfiled
    callSlowPath(_slow_path_create_this)
    dispatch()

.isProfiled:
    jumpToOrdinaryHandler(size, threads_op_create_this)
end)

threadsOp(op_create_lexical_environment, OpCreateLexicalEnvironment, macro (size, get, dispatch, metadata, return)
    createLexicalEnvironment(size, get, return, fenceAfterAllocationWithThreads, macro (space, hasNone)
        loadCurrentVM(space)
        addp VMCellSpace, space
    end)
end)

threadsOpWithProfiles(op_get_by_id, OpGetById, profileNoOperand, macro (size, get, dispatch, metadata, return)
    get(m_base, t0)
    loadOperandInRegister(size, t0, t3, .baseIsConstant)
.haveBase:
    btqnz t3, notCellMask, .slow
    metadata(t2, t1)
.lookUp:
    performGetByIDWithThreads(OpGetById, m_modeMetadata, .otherStructure, .slow, return)

.otherStructure:
    bbeq JSCell::m_type[t3], StringType, .string
    loadIdentifier(size, OpGetById, m_property, a1, t5)
    move t3, a0
    leap OpGetById::Metadata::m_modeMetadata[t2], a2
    loadCurrentVM(a3)
    callLeaf(_llint_get_by_id_from_cache_of_thread)
    returnValueOrCallGetter(size, get, return, .slow)

.string:
    loadp CodeBlock[cfr], t3
    loadp CodeBlock::m_globalObject[t3], t3
    loadp JSGlobalObject::m_stringPrototype[t3], t3
    jmp .lookUp

.baseIsConstant:
    loadConstantOperand(size, t0, t3, .haveBase)

.slow:
    callSlowPath(_llint_slow_path_get_by_id_with_threads)
    dispatch()
end)

threadsJITOp(op_get_by_id_with_this, OpGetByIdWithThis, macro (size, get, dispatch, metadata, return)
    callSlowPath(_llint_slow_path_get_by_id_with_this)
    branchIfException(_llint_throw_from_slow_path_trampoline)
    loadVariable(get, m_dst, t0)
    valueProfile(size, OpGetByIdWithThis, m_valueProfile, t0, t1)
    dispatch()
end)

threadsOpWithProfiles(op_get_length, OpGetLength, profileBase, macro (size, get, dispatch, metadata, return)
    get(m_base, t1)
    loadOperandInRegister(size, t1, t0, .slow)
    btqnz t0, notCellMask, .slow
    bbneq JSCell::m_type[t0], ArrayType, .notArray
    loadButterflyWithThreads(constexpr UndecidedShape, .mayMove)
    loadi -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], t2
.haveLength:
    orq numberTag, t2
    return(t2)

.mayMove:
    # With compiled code, a restricted array keeps its type.
    btbnz JSCell::m_flags[t0], OverridesGetPrototype, .slow
    readMovingButterfly(.slow, macro (noValue)
        loadi -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], t3
        bilt t3, 0, noValue
        orq numberTag, t3
    end)
    return(t3)

.notArray:
    bbneq JSCell::m_type[t0], StringType, .notString
    loadFlagsAndLengthOfString(t0, t1, t2)
    jmp .haveLength

.notString:
    move t0, t3
    metadata(t2, t1)
    performGetByIDWithThreads(OpGetLength, m_modeMetadata, .otherStructure, .slow, return)

.otherStructure:
    move t3, a0
    leap OpGetLength::Metadata::m_modeMetadata[t2], a1
    loadCurrentVM(a2)
    callLeaf(_llint_get_length_from_cache_of_thread)
    returnValueOrCallGetter(size, get, return, .slow)

.slow:
    callSlowPath(_llint_slow_path_get_length_with_threads)
    dispatch()
end)

threadsOp(op_instanceof, OpInstanceof, macro (size, get, dispatch, metadata, return)
    macro getWithoutProfile(opcodeStruct, modeMetadataName, valueProfileName, slow, size, return)
        performGetByIDWithThreads(opcodeStruct, modeMetadataName, slow, slow, return)
    end

    instanceofImpl(size, get, dispatch, metadata, getWithoutProfile, macro (store) end)
end)

threadsJITOp(op_instanceof, OpInstanceof, macro (size, get, dispatch, metadata, return)
    instanceofImpl(size, get, dispatch, metadata, performGetByIDWithThreadsAndProfile, macro (store)
        defineReturnLabel(llint_threads_jit_op_instanceof, size)
    end)
end)

macro getOwnPropertyOpWithThreads(opcodeName, opcodeStruct, checkKey)
    threadsOpWithProfiles(op_%opcodeName%, opcodeStruct, profileNoOperand, macro (size, get, dispatch, metadata, return)
        metadata(t2, t0)
        checkKey(size, get, .slow)
        get(m_base, t0)
        loadConstantOrVariableCell(size, t0, t3, .slow)
        loadi JSCell::m_structureID[t3], t5
        bineq t5, %opcodeStruct%::Metadata::m_structureID[t2], .slow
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

# For the callbacks the base is in t3 and the metadata in t5.
macro storeOpWithThreads(opcodeName, opcodeStruct, otherStructure, check, store)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
    .again:
        get(m_base, t0)
        loadOperandInRegister(size, t0, t3, .slow)
        btqnz t3, notCellMask, .slow
        metadata(t5, t2)
        loadi %opcodeStruct%::Metadata::m_oldStructureID[t5], t2
        bineq t2, JSCell::m_structureID[t3], .notAtSite
        check(size, get, .slow)

        loadb JSCell::m_indexingTypeAndMisc[t3], t0
        btinz t0, CellIsLockedOrShared, .slow
        tryLockCell(t3, t1, loadCurrentVM, .slow)
        loadi %opcodeStruct%::Metadata::m_oldStructureID[t5], t2
        bineq t2, JSCell::m_structureID[t3], .unlockAndSlow
        store(size, get)
        loadi %opcodeStruct%::Metadata::m_newStructureID[t5], t1
        btinz t1, .transition
        unlockCell(t3)
        btqz t2, notCellMask, .storedCell
        dispatch()

    .transition:
        threadsStoreFence()
        storei t1, JSCell::m_structureID[t3]
        unlockCell(t3)
    .storedCell:
        writeBarrierAndDispatch(dispatch)

    .notAtSite:
        otherStructure(size, get, dispatch, .again, .slow)
    .slow:
        callSlowPath(_llint_slow_path_%opcodeName%)
        dispatch()

    .unlockAndSlow:
        unlockCell(t3)
        jmp .slow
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

storeOpWithThreads(put_by_id, OpPutById, macro (size, get, dispatch, again, slow)
    move 0, a1
    getu(size, OpPutById, m_flags, t0)
    btinz t0, constexpr PutByIdFlagsFits::s_isDirectBit, .isDirect
    loadIdentifier(size, OpPutById, m_property, a1, t0)
.isDirect:
    move t3, a0
    move t5, a2
    loadCurrentVM(a3)
    callLeaf(_llint_put_by_id_from_cache_of_thread)
    bpeq r0, 1, again
    btpz r0, slow
    callAccessor(size, get, FrameSizeForSetter, 2, macro ()
        get(m_value, t3)
        loadConstantOrVariable(size, t3, t2)
        storeq t2, FirstArgumentOffset - CallerFrameAndPCSize[sp]
    end, slow)
    dispatch()
end, macro (size, get, slow)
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

storeOpWithThreads(put_private_name, OpPutPrivateName, macro (size, get, dispatch, again, slow) end, macro (size, get, slow)
    get(m_property, t0)
    loadConstantOrVariable(size, t0, t1)
    bpneq t1, OpPutPrivateName::Metadata::m_property[t5], slow
end, macro (size, get)
    storeCachedProperty(OpPutPrivateName, size, get)
end)

storeOpWithThreads(set_private_brand, OpSetPrivateBrand, macro (size, get, dispatch, again, slow) end, macro (size, get, slow)
    get(m_brand, t0)
    loadConstantOrVariable(size, t0, t1)
    bpneq t1, OpSetPrivateBrand::Metadata::m_brand[t5], slow
end, macro (size, get) end)

threadsOpWithProfiles(op_get_by_val, OpGetByVal, profileBase, macro (size, get, dispatch, metadata, return)
    get(m_base, t2)
    loadOperandInRegister(size, t2, t0, .baseIsConstant)
.haveBase:
    btqnz t0, notCellMask, .slow
    get(m_property, t3)
    loadConstantOrVariableInt32(size, t3, t1, .notIndex)
    sxi2q t1, t1
    loadElementWithThreads(.noElement)
    return(t3)

.noElement:
    bbeq JSCell::m_type[t0], StringType, .string
    getByValTypedArray(t0, t1, macro (result, scratch)
        orq numberTag, result
        return(result)
    end, macro (result, scratch1, scratch2, unused)
        returnDouble(result, return)
    end, macro (scratch) end, .mayMove)

.mayMove:
    get(m_base, t2)
    loadConstantOrVariable(size, t2, t0)
    loadMovingElement(.slow)
    return(t3)

.string:
    loadp JSString::m_fiber[t0], t2
    btpnz t2, isRopeInPointer, .slow
    biaeq t1, StringImpl::m_length[t2], .slow
    loadStringCharacter(t2, t1, t0, .slow)
    loadCurrentVM(t1)
    loadp VM::smallStrings + SmallStrings::m_singleCharacterStrings[t1, t0, PtrSize], t0
    return(t0)

.notIndex:
    btqnz t1, notCellMask, .slow
    bbneq JSCell::m_type[t1], SymbolType, .slow
    move t0, a0
    move t1, a1
    loadCurrentVM(a2)
    callLeaf(_llint_get_by_symbol_from_cache_of_thread)
    returnValueOrCallGetter(size, get, return, .slow)

.baseIsConstant:
    loadConstantOperand(size, t2, t0, .haveBase)

.slow:
    callSlowPath(_llint_slow_path_get_by_val)
    dispatch()
end)

# The indexing byte is in t0 and the value in t2. Leaves in t6 what is stored for it, if it fits and the cell is not locked.
macro encodeElement(tag, slow)
    move t2, t6
    move t0, t1
    andi IndexingShapeMask | CopyOnWrite | CellIsLocked, t1
    bieq t1, ContiguousShape, .fits
    bqaeq t2, tag, .int32
    bineq t1, DoubleShape, slow
    btqz t2, tag, slow
    addq tag, t6
    fq2d t6, ft0
    bdeq ft0, ft0, .fits
    jmp slow

.int32:
    bieq t1, Int32Shape, .fits
    bineq t1, DoubleShape, slow
    ci2ds t2, ft0
    fd2q ft0, t6
.fits:
end

macro putByValOpWithThreads(opcodeName, opcodeStruct, putInTypedArray)
    threadsOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        get(m_base, t0)
        loadOperandInRegister(size, t0, t3, .slow)
        btqnz t3, notCellMask, .slow
        get(m_property, t0)
        loadConstantOrVariableInt32(size, t0, t5, .slow)
        sxi2q t5, t5
        loadb JSCell::m_indexingTypeAndMisc[t3], t0
        btiz t0, IndexingShapeMask, .noElements
        get(m_value, t1)
        loadConstantOrVariable(size, t1, t2)
        encodeElement(numberTag, .slow)
        btinz t0, CellIsLockedOrShared, .shared
        tryLockCell(t3, t1, loadCurrentVM, .slow)
        loadp JSObjectWithButterfly::m_butterfly[t3], t1
        biaeq t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t1], .beyondLength
        storeq t6, [t1, t5, 8]
    .unlock:
        unlockCell(t3)
    .stored:
        btqz t2, notCellMask, .storedCell
        dispatch()

    .storedCell:
        writeBarrierAndDispatch(dispatch)

    .beyondLength:
        biaeq t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength[t1], .unlockAndSlow
        storeq t6, [t1, t5, 8]
        addi 1, t5
        storei t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t1]
        jmp .unlock

    # JSObject::tryOverwriteElement()
    .shared:
        loadCurrentVM(t7)
        loadp (constexpr (VM::offsetOfSlotOfMachineCode()))[t7], t7
        leap JSCell::m_indexingTypeAndMisc[t3], t1
        storep t1, [t7]
        fence
        checkIndexingType(t3, t0, t1, .leaveSlotAndSlow)
        dependOn(t1, t3)
        loadp JSObjectWithButterfly::m_butterfly[t3], t1
        biaeq t5, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t1], .leaveSlotAndSlow
        storeq t6, [t1, t5, 8]
        threadsStoreFence()
        storep 0, [t7]
        jmp .stored

    .leaveSlotAndSlow:
        storep 0, [t7]
        jmp .slow

    .unlockAndSlow:
        unlockCell(t3)
    .slow:
        callSlowPath(_llint_slow_path_%opcodeName%)
        dispatch()

    .noElements:
        move t3, t1
        move t5, t3
        putInTypedArray(size, get, dispatch, macro (scratch) end, .slow)
    end)
end

putByValOpWithThreads(put_by_val, OpPutByVal, putByValNumberTypedArray)
putByValOpWithThreads(put_by_val_direct, OpPutByValDirect, macro (size, get, dispatch, setLargeTypedArray, slow)
    jmp slow
end)

# For readMovingButterfly(). Leaves the ArrayProfileFlag of a store to the index in t1.
macro loadFlagOfStore(none)
    biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength[t3], .outOfBounds
    biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t3], .hole
    bibeq t5, ContiguousShape - Int32Shape, none
    btqnz ArrayStorage::m_vector[t3, t1, 8], none
.hole:
    move constexpr ArrayProfileFlag::MayStoreHole, t3
    jmp .haveFlag
.outOfBounds:
    move constexpr ArrayProfileFlag::OutOfBounds, t3
.haveFlag:
end

macro putByValOpForJIT(opcodeName, opcodeStruct)
    threadsJITOp(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        profileBase(size, opcodeStruct, get, metadata)
        btqnz t0, notCellMask, .store
        get(m_property, t3)
        loadConstantOrVariableInt32(size, t3, t1, .store)
        sxi2q t1, t1
        btbnz JSCell::m_indexingTypeAndMisc[t0], CopyOnWrite, .store
        loadButterflyWithThreads(Int32Shape, .mayMove)
        loadFlagOfStore(.store)
    .addFlag:
        metadata(t5, t0)
        loadi %opcodeStruct%::Metadata::m_arrayProfile.m_arrayProfileFlags[t5], t0
        ori t3, t0
        storei t0, %opcodeStruct%::Metadata::m_arrayProfile.m_arrayProfileFlags[t5]
    .store:
        jumpToOrdinaryHandler(size, threads_op_%opcodeName%)

    .mayMove:
        readMovingButterfly(.store, loadFlagOfStore)
        jmp .addFlag
    end)
end

putByValOpForJIT(put_by_val, OpPutByVal)
putByValOpForJIT(put_by_val_direct, OpPutByValDirect)

threadsOpWithProfiles(op_get_from_scope, OpGetFromScope, profileNoOperand, macro (size, get, dispatch, metadata, return)
    metadata(t5, t0)
    loadb OpGetFromScope::Metadata::m_getPutInfo + GetPutInfo::m_operand[t5], t0
    loadp OpGetFromScope::Metadata::m_operand[t5], t1
    bineq t0, ClosureVar, .notClosureVar
    loadVariable(get, m_scope, t0)
    loadq JSLexicalEnvironment_variables[t0, t1, 8], t0
    return(t0)

.notClosureVar:
    bia t0, GlobalLexicalVar, .notGlobal
    bieq t0, GlobalProperty, .property
    loadq [t1], t0
    btqz t0, .slow
    return(t0)

.notGlobal:
    bineq t0, LazyClosureVar, .withChecks
    loadVariable(get, m_scope, t0)
    loadq JSLexicalEnvironment_variables[t0, t1, 8], t0
    btqz t0, .slow
    return(t0)

.withChecks:
    bieq t0, GlobalPropertyWithVarInjectionChecks, .property
    jumpToOrdinaryHandler(size, op_get_from_scope)

.property:
    loadVariable(get, m_scope, t3)
    loadi JSCell::m_structureID[t3], t2
    bineq t2, OpGetFromScope::Metadata::m_structureID[t5], .slow
    loadPropertyOfStructure(t3, t2, t1, t0, .slow)
    return(t0)

.slow:
    callSlowPath(_llint_slow_path_get_from_scope)
    dispatch()
end)

# A slot that never moves needs no lock. The cell is in t3 and the index in t5.
macro storeInFixedSlot(size, get, dispatch, offsetOfSlots)
    get(m_value, t1)
    loadConstantOrVariable(size, t1, t2)
    btqz t2, notCellMask, .cell
    storeq t2, offsetOfSlots[t3, t5, 8]
    dispatch()

.cell:
    threadsStoreFence()
    storeq t2, offsetOfSlots[t3, t5, 8]
    writeBarrierAndDispatch(dispatch)
end

threadsOp(op_put_to_scope, OpPutToScope, macro (size, get, dispatch, metadata, return)
    metadata(t5, t0)
    loadi OpPutToScope::Metadata::m_getPutInfo + GetPutInfo::m_operand[t5], t0
    andi ResolveTypeMask, t0
    bieq t0, ClosureVar, .closureVar
    bineq t0, ResolvedClosureVar, .other
    btpnz OpPutToScope::Metadata::m_watchpointSet[t5], .other
.closureVar:
    loadVariable(get, m_scope, t3)
    loadp OpPutToScope::Metadata::m_operand[t5], t5
    storeInFixedSlot(size, get, dispatch, JSLexicalEnvironment_variables)

.other:
    threadsStoreFence()
    bieq t0, GlobalProperty, .slow
    bieq t0, GlobalPropertyWithVarInjectionChecks, .slow
    jumpToOrdinaryHandler(size, op_put_to_scope)

.slow:
    callSlowPath(_llint_slow_path_put_to_scope)
    dispatch()
end)

threadsOp(op_put_internal_field, OpPutInternalField, macro (size, get, dispatch, metadata, return)
    loadVariable(get, m_base, t3)
    getu(size, OpPutInternalField, m_index, t5)
    storeInFixedSlot(size, get, dispatch, JSInternalFieldObjectImpl_internalFields)
end)

threadsOp(op_put_to_arguments, OpPutToArguments, macro (size, get, dispatch, metadata, return)
    loadVariable(get, m_arguments, t3)
    getu(size, OpPutToArguments, m_index, t5)
    storeInFixedSlot(size, get, dispatch, DirectArguments_storage)
end)

threadsJITOp(op_iterator_open, OpIteratorOpen, macro (size, get, dispatch, metadata, return)
    iteratorOpenImpl(size, get, dispatch, metadata, threads_jit_op_iterator_open, performGetByIDWithThreadsAndProfile)
end)

threadsJITOp(op_async_iterator_open, OpAsyncIteratorOpen, macro (size, get, dispatch, metadata, return)
    asyncIteratorOpenImpl(size, get, dispatch, metadata, threads_jit_op_async_iterator_open, performGetByIDWithThreadsAndProfile)
end)

# Falls through for what is no fast array, so the ordinary code's load of an element is never reached. profileElement finds that in t3, and keeps t1.
macro stepFastArray(size, get, dispatch, profileElement)
    loadVariable(get, m_next, t1)
    btqz t1, notCellMask, .notFastArray
    loadVariable(get, m_iterator, t0)
    loadCurrentVM(t2)
    bpneq t0, VM::m_fastArraySentinel[t2], .notFastArray
    bqb t1, numberTag, .slow
    loadVariable(get, m_iterable, t0)
    btqnz t0, notCellMask, .slow
    btbz JSCell::m_indexingTypeAndMisc[t0], IsArray, .slow
    zxi2q t1, t1
    loadElementWithThreads(.mayMove)
.haveElement:
    profileElement()
    storeVariable(get, m_value, t3, t0)
    move ValueFalse, t3
    storeVariable(get, m_done, t3, t0)
    addi 1, t1
    orq numberTag, t1
    storeVariable(get, m_next, t1, t0)
    dispatch()

.mayMove:
    loadMovingElement(.slow)
    jmp .haveElement

.slow:
    size(macro () callSlowPath(_iterator_next_fast_array_narrow) end, macro () callSlowPath(_iterator_next_fast_array_wide16) end, macro () callSlowPath(_iterator_next_fast_array_wide32) end, macro (callOp) callOp() end)
    dispatch()

.notFastArray:
end

threadsOp(op_iterator_next, OpIteratorNext, macro (size, get, dispatch, metadata, return)
    stepFastArray(size, get, dispatch, macro () end)
    jumpToOrdinaryHandler(size, op_iterator_next)
end)

threadsJITOp(op_iterator_next, OpIteratorNext, macro (size, get, dispatch, metadata, return)
    stepFastArray(size, get, dispatch, macro ()
        metadata(t5, t0)
        loadVariable(get, m_iterable, t2)
        arrayProfile(OpIteratorNext::Metadata::m_iterableProfile, t2, t5, t0)
        orh constexpr IterationMode::FastArray, OpIteratorNext::Metadata::m_iterationMetadata + IterationModeMetadata::seenModes[t5]
        valueProfile(size, OpIteratorNext, m_valueValueProfile, t3, t0)
    end)
    iteratorNextImpl(size, get, dispatch, metadata, threads_jit_op_iterator_next, performGetByIDWithThreadsAndProfile)
end)

threadsOp(op_get_property_enumerator, OpGetPropertyEnumerator, macro (size, get, dispatch, metadata, return)
    get(m_base, t1)
    loadConstantOrVariableCell(size, t1, t0, .slow)

    # Both at one moment: while another thread changes a property's attributes, the old structure is there and the object is locked.
    threadsLoadFence()
    loadq JSCell::m_structureID[t0], t1
    move t1, t2
    urshiftq 32, t2
    andi IndexingTypeMask | CellIsLocked, t2
    bia t2, ArrayWithUndecided, .slow

    zxi2q t1, t1
    structureIDToStructureWithScratch(t1, t2)
    loadp Structure::m_previousOrRareData[t1], t1
    btpz t1, .slow
    bbeq JSCell::m_type[t1], StructureType, .slow
    loadp StructureRareData::m_cachedPropertyNameEnumeratorAndFlag[t1], t1
    btpz t1, .slow
    btpnz t1, (constexpr StructureRareData::cachedPropertyNameEnumeratorIsValidatedViaTraversingFlag), .slow
    return(t1)

.slow:
    callSlowPath(_slow_path_get_property_enumerator)
    dispatch()
end)

macro profileEnumeratorMode(size, opcodeStruct, get, metadata)
    metadata(t5, t0)
    loadVariable(get, m_mode, t0)
    loadb %opcodeStruct%::Metadata::m_enumeratorMetadata[t5], t1
    ori t0, t1
    storeb t1, %opcodeStruct%::Metadata::m_enumeratorMetadata[t5]
end

threadsOpWithProfiles(op_enumerator_get_by_val, OpEnumeratorGetByVal, profileEnumeratorMode, macro (size, get, dispatch, metadata, return)
    loadVariable(get, m_mode, t0)
    bbneq t0, constexpr JSPropertyNameEnumerator::OwnStructureMode, .slow
    get(m_base, t1)
    loadConstantOrVariableCell(size, t1, t3, .slow)
    loadVariable(get, m_enumerator, t2)
    loadi JSCell::m_structureID[t3], t5
    bineq t5, JSPropertyNameEnumerator::m_cachedStructureIDForNamesAndOffsets[t2], .slow
    loadVariable(get, m_index, t1)
    zxi2q t1, t1
    loadi JSPropertyNameEnumerator::m_cachedInlineCapacity[t2], t2
    bib t1, t2, .haveOffset
    subi t2, t1
    addi firstOutOfLineOffset, t1
.haveOffset:
    loadPropertyOfStructure(t3, t5, t1, t0, .slow)
    return(t0)

.slow:
    callSlowPath(_slow_path_enumerator_get_by_val)
    dispatch()
end)

threadsOp(op_enumerator_put_by_val, OpEnumeratorPutByVal, macro (size, get, dispatch, metadata, return)
    callSlowPath(_slow_path_enumerator_put_by_val)
    dispatch()
end)

# Like the thunks of LowLevelInterpreterAOT.asm.
endSectionPart()
section "trampolines"

beginSigningLinkRegister
global _llint_threads_array_push_thunk
_llint_threads_array_push_thunk:
    bineq CalleeFrameAtEntry + ArgumentCountIncludingThis + LowWordOffset[sp], 2, .threadsPushHostFunction
    loadq CalleeFrameAtEntry + ThisArgumentOffset[sp], t3
    loadq CalleeFrameAtEntry + FirstArgumentOffset[sp], t2
    move constexpr JSValue::NumberTag, t5
    addq NotCellMaskLowBits, t5, t7
    btqnz t3, t7, .threadsPushHostFunction
    bbneq JSCell::m_type[t3], ArrayType, .threadsPushHostFunction
    loadb JSCell::m_indexingTypeAndMisc[t3], t0
    btinz t0, CellIsLockedOrShared, .threadsPushHostFunction
    encodeElement(t5, .threadsPushHostFunction)
    andq t7, t2
    tryLockCell(t3, t1, macro (vm) jmp .threadsPushHostFunction end, .threadsPushHostFunction)
    loadp JSObjectWithButterfly::m_butterfly[t3], t7
    loadi -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t7], t1
    biaeq t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength[t7], .threadsPushIsFull
    storeq t6, [t7, t1, 8]
    addi 1, t1
    storei t1, -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength[t7]
    unlockCell(t3)
    orq t5, t1
    btqz t2, .threadsPushedCell
    move t1, r0
    ret

.threadsPushedCell:
    preserveCallerPCAndCFR()
    move t3, a0
    move t1, a1
    cCall2(_llint_write_barrier_of_current_thread)
    restoreCallerPCAndCFR()
    ret

.threadsPushIsFull:
    unlockCell(t3)
.threadsPushHostFunction:
    jumpToHostFunction()

global _llint_threads_bound_function_call_thunk
_llint_threads_bound_function_call_thunk:
    loadp CalleeFrameAtEntry + Callee[sp], t3
    btinz (constexpr (JSBoundFunction::offsetOfBoundArgsLength()))[t3], .threadsBoundHostFunction
    loadp (constexpr (JSBoundFunction::offsetOfTargetFunction()))[t3], t0
    loadCodeOfFunction(t0, .threadsBoundHostFunction)
    loadq (constexpr (JSBoundFunction::offsetOfBoundThis()))[t3], t3
    storeq t3, CalleeFrameAtEntry + ThisArgumentOffset[sp]
    storep t0, CalleeFrameAtEntry + Callee[sp]
    storep t5, CalleeFrameAtEntry + CodeBlock[sp]
    jmp t1, JSEntryPtrTag

.threadsBoundHostFunction:
    jumpToHostFunction()

global _llint_threads_typed_array_length_thunk
_llint_threads_typed_array_length_thunk:
    loadq CalleeFrameAtEntry + ThisArgumentOffset[sp], t3
    move constexpr JSValue::NotCellMask, t1
    btqnz t3, t1, .threadsLengthHostFunction
    loadb JSCell::m_type[t3], t1
    subi FirstTypedArrayType, t1
    biaeq t1, constexpr NumberOfTypedArrayTypesExcludingDataView, .threadsLengthHostFunction
    btbnz JSArrayBufferView::m_mode[t3], (constexpr isResizableOrGrowableSharedMode), .threadsLengthHostFunction
    loadq JSArrayBufferView::m_length[t3], t1
    bqa t1, 0x7fffffff, .threadsLengthHostFunction
    move constexpr JSValue::NumberTag, r0
    orq t1, r0
    ret

.threadsLengthHostFunction:
    jumpToHostFunction()
endSigningLinkRegister

endSectionPart()
section "bytecode"

entry(llint_threads, macro ()
    macro useHandler(origin, opcodeName)
        setEntryAddress(constexpr %opcodeName%, _llint_%origin%_%opcodeName%)
        setEntryAddressWide16(constexpr %opcodeName%, _llint_%origin%_%opcodeName%_wide16)
        setEntryAddressWide32(constexpr %opcodeName%, _llint_%origin%_%opcodeName%_wide32)
    end

    useHandler(threads, op_add)
    useHandler(threads, op_construct)
    useHandler(threads, op_create_lexical_environment)
    useHandler(threads, op_create_this)
    useHandler(threads, op_dec)
    useHandler(threads, op_div)
    useHandler(threads, op_enumerator_get_by_val)
    useHandler(threads, op_enumerator_put_by_val)
    useHandler(threads, op_get_by_id)
    useHandler(threads, op_get_by_id_direct)
    useHandler(threads, op_get_by_val)
    useHandler(threads, op_get_from_scope)
    useHandler(threads, op_get_length)
    useHandler(threads, op_get_private_name)
    useHandler(threads, op_get_property_enumerator)
    useHandler(threads, op_instanceof)
    useHandler(threads, op_iterator_next)
    useHandler(threads, op_negate)
    useHandler(threads, op_new_object)
    useHandler(threads, op_put_by_id)
    useHandler(threads, op_put_by_val)
    useHandler(threads, op_put_by_val_direct)
    useHandler(threads, op_put_internal_field)
    useHandler(threads, op_put_private_name)
    useHandler(threads, op_put_to_arguments)
    useHandler(threads, op_put_to_scope)
    useHandler(threads, op_set_private_brand)
    useHandler(threads, op_tail_call_varargs)
    useHandler(threads, op_to_number)
    useHandler(threads, op_to_numeric)
    useHandler(threads, op_to_this)

    useHandler(aot, op_bitand)
    useHandler(aot, op_bitor)
    useHandler(aot, op_bitxor)
    useHandler(aot, op_call)
    useHandler(aot, op_call_ignore_result)
    useHandler(aot, op_inc)
    useHandler(aot, op_jfalse)
    useHandler(aot, op_jgreater)
    useHandler(aot, op_jgreatereq)
    useHandler(aot, op_jless)
    useHandler(aot, op_jlesseq)
    useHandler(aot, op_jngreater)
    useHandler(aot, op_jngreatereq)
    useHandler(aot, op_jnless)
    useHandler(aot, op_jnlesseq)
    useHandler(aot, op_jnstricteq)
    useHandler(aot, op_jstricteq)
    useHandler(aot, op_jtrue)
    useHandler(aot, op_loop_hint)
    useHandler(aot, op_lshift)
    useHandler(aot, op_mod)
    useHandler(aot, op_mov)
    useHandler(aot, op_mul)
    useHandler(aot, op_nstricteq)
    useHandler(aot, op_resolve_scope)
    useHandler(aot, op_ret)
    useHandler(aot, op_rshift)
    useHandler(aot, op_stricteq)
    useHandler(aot, op_sub)
    useHandler(aot, op_tail_call)
    useHandler(aot, op_to_string)
    useHandler(aot, op_typeof)
    useHandler(aot, op_typeof_is_function)
    useHandler(aot, op_typeof_is_object)
    useHandler(aot, op_unsigned)
    useHandler(aot, op_urshift)

    setEntryAddress(constexpr llint_program_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_module_program_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_eval_prologue, _llint_threads_prologue)
    setEntryAddress(constexpr llint_function_for_call_prologue, _llint_threads_function_prologue)
    setEntryAddress(constexpr llint_function_for_construct_prologue, _llint_threads_function_prologue)
    setEntryAddress(constexpr llint_function_for_call_arity_check, _llint_threads_function_arity_check)
    setEntryAddress(constexpr llint_function_for_construct_arity_check, _llint_threads_function_arity_check)
end)

# On top of those, where a JIT takes over.
entry(llint_threads_jit, macro ()
    macro useHandler(origin, opcodeName)
        setEntryAddress(constexpr %opcodeName%, _llint_%origin%_%opcodeName%)
        setEntryAddressWide16(constexpr %opcodeName%, _llint_%origin%_%opcodeName%_wide16)
        setEntryAddressWide32(constexpr %opcodeName%, _llint_%origin%_%opcodeName%_wide32)
    end

    macro useHandlerForJIT(opcodeName)
        setEntryAddress(constexpr %opcodeName%, _llint_threads_%opcodeName%_for_jit)
        setEntryAddressWide16(constexpr %opcodeName%, _llint_threads_%opcodeName%_for_jit_wide16)
        setEntryAddressWide32(constexpr %opcodeName%, _llint_threads_%opcodeName%_for_jit_wide32)
    end

    macro useOrdinaryHandler(opcodeName)
        setEntryAddress(constexpr %opcodeName%, _llint_%opcodeName%)
        setEntryAddressWide16(constexpr %opcodeName%, _llint_%opcodeName%_wide16)
        setEntryAddressWide32(constexpr %opcodeName%, _llint_%opcodeName%_wide32)
    end

    useHandler(threads, op_loop_hint)

    useHandlerForJIT(op_add)
    useHandlerForJIT(op_async_iterator_open)
    useHandlerForJIT(op_bitand)
    useHandlerForJIT(op_bitor)
    useHandlerForJIT(op_bitxor)
    useHandlerForJIT(op_create_this)
    useHandlerForJIT(op_dec)
    useHandlerForJIT(op_enumerator_get_by_val)
    useHandlerForJIT(op_get_by_id)
    useHandlerForJIT(op_get_by_id_direct)
    useHandlerForJIT(op_get_by_id_with_this)
    useHandlerForJIT(op_get_by_val)
    useHandlerForJIT(op_get_from_scope)
    useHandlerForJIT(op_get_length)
    useHandlerForJIT(op_get_private_name)
    useHandlerForJIT(op_inc)
    useHandlerForJIT(op_instanceof)
    useHandlerForJIT(op_iterator_next)
    useHandlerForJIT(op_iterator_open)
    useHandlerForJIT(op_lshift)
    useHandlerForJIT(op_mul)
    useHandlerForJIT(op_negate)
    useHandlerForJIT(op_put_by_val)
    useHandlerForJIT(op_put_by_val_direct)
    useHandlerForJIT(op_rshift)
    useHandlerForJIT(op_sub)
    useHandlerForJIT(op_tail_call)
    useHandlerForJIT(op_to_number)
    useHandlerForJIT(op_to_numeric)
    if X86_64
        useHandlerForJIT(op_div)
    else
        useOrdinaryHandler(op_div)
    end

    useOrdinaryHandler(op_call)
    useOrdinaryHandler(op_call_ignore_result)
    useOrdinaryHandler(op_construct)
    useOrdinaryHandler(op_to_this)
    useOrdinaryHandler(op_unsigned)

    setEntryAddress(constexpr llint_program_prologue, _llint_threads_jit_prologue)
    setEntryAddress(constexpr llint_module_program_prologue, _llint_threads_jit_prologue)
    setEntryAddress(constexpr llint_eval_prologue, _llint_threads_jit_prologue)
    setEntryAddress(constexpr llint_function_for_call_prologue, _llint_threads_jit_for_call_prologue)
    setEntryAddress(constexpr llint_function_for_construct_prologue, _llint_threads_jit_for_construct_prologue)
    setEntryAddress(constexpr llint_function_for_call_arity_check, _llint_threads_jit_for_call_arity_check)
    setEntryAddress(constexpr llint_function_for_construct_arity_check, _llint_threads_jit_for_construct_arity_check)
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
