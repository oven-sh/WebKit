const PyFields = JSInternalFieldObjectImpl_internalFields
const PyTupleItems = PyFields + SlotSize
const PyCallableType = constexpr PyCallableType
const PyCounts = constexpr CountsReferences
const PyIsLent = constexpr OverridesGetOwnPropertySlot
const PyOne = constexpr OneReference
const PyFull = 256 - PyOne
const PyOwnsCallee = 1
const PyOwnsThis = 4
const PyOwnership = FirstArgumentOffset - PrologueStackPointerDelta
const PyCellValue = constexpr Py::offsetOfGlobalValue
const PublicLength = -sizeof IndexingHeader + IndexingHeader::u.lengths.publicLength
const VectorLength = -sizeof IndexingHeader + IndexingHeader::u.lengths.vectorLength

# JSValue::decodeBoxedNaN(). The bits are lost.
macro pyDecodeMagnitude(bits, value, done)
    lshiftq 12, bits
    bqgteq bits, 0, .small
    lshiftq 1, bits
    subq 0x2000, bits
    bqaeq bits, 0x4000, done
    urshiftq 1, bits
    orq 0x8000000000000000, bits
.small:
    urshiftq 12, bits
    subq 1, bits
    cq2ds bits, value
end

macro pyDecodeFloat(bits, value)
    bdeq value, value, .done
    bqlt bits, 0, .negative
    pyDecodeMagnitude(bits, value, .nan)
    jmp .done
.nan:
    fd2q value, bits
    urshiftq 51, bits
    lshiftq 51, bits
    fq2d bits, value
    jmp .done
.negative:
    pyDecodeMagnitude(bits, value, .nan)
    fd2q value, bits
    orq 0x8000000000000000, bits
    fq2d bits, value
.done:
end

# Calls operation t3 with t0, t1 and t2.
macro pyCallOperation()
    loadp CodeBlock[cfr], t5
    loadp CodeBlock::m_vm[t5], t5
    pyCallOperationOfVM()
end

macro pyCallOperationOfVM()
    storep cfr, VM::topCallFrame[t5]
    loadp VM::pythonOperations[t5], t5
    loadp [t5, t3, 8], t3
    move t0, a0
    if C_LOOP
        crash()
    else
        call t3, HostFunctionPtrTag
    end
end

macro pyCallWithoutCheck()
    storePC()
    pyCallOperation()
    loadp CodeBlock[cfr], t5
    bpneq CodeBlock::m_instructionsRawPointer[t5], PB, _py_complete_instruction_trampoline
    loadPC()
end

macro pyLoadCount(value, count, doesNotCount)
    btqnz value, notCellMask, doesNotCount
    btqz value, doesNotCount
    loadb JSCell::m_flags[value], count
    btiz count, PyCounts, doesNotCount
end

# These do nothing if they fail.
macro pyRetain(value, slow)
    pyLoadCount(value, t6, .done)
    subi PyOne, t6
    biaeq t6, PyFull - PyOne, slow
    addi 2 * PyOne, t6
    storeb t6, JSCell::m_flags[value]
.done:
end

macro pyRelease(value, slow)
    pyLoadCount(value, t6, .done)
    subi PyOne, t6
    bilt t6, PyOne, slow
    storeb t6, JSCell::m_flags[value]
.done:
end

# Before the value replaces what is in the slot.
macro pyCount(slot, value, slow)
    loadq slot, t7
    pyLoadCount(t7, t6, .retain)
    bib t6, 2 * PyOne, slow
.retain:
    pyRetain(value, slow)
    pyRelease(t7, slow)
end

macro pyRetainAndDispatch(dispatch)
    pyRetain(t0, .slow)
    dispatch()
.slow:
    move constexpr Py::Operation::retain, t3
    pyCallWithoutCheck()
    dispatch()
end

macro pyReleaseAndDispatch(dispatch)
    pyRelease(t0, .slow)
    dispatch()
.slow:
    move constexpr Py::Operation::letGo, t3
    pyCallWithoutCheck()
    dispatch()
end

macro pyCall()
    pyCallWithoutCheck()
    btqz r0, _llint_throw_from_slow_path_trampoline
end

# Preserves the CodeBlock in t1.
macro pyPrologue()
    loadp CodeBlock::m_unlinkedCode[t1], t0
    loadi UnlinkedCodeBlock::m_pythonArgumentCountIncludingThis[t0], t0
    btiz t0, .done
    bineq t0, LowWordOffset + ArgumentCountIncludingThis[cfr], .slow
    loadq ThisArgumentOffset - SlotSize[cfr, t0, 8], t0
    btqz t0, .slow
    loadp CodeBlock::m_vm[t1], t0
    bpbeq VM::pythonStackLimit[t0], cfr, .done
.slow:
    move constexpr Py::Operation::enter, t3
    pyCall()
    loadp CodeBlock[cfr], t1
    bqeq r0, ValueUndefined, .done
    jmp r0, JSEntryPtrTag
.done:
end

macro pyOperands(size, get)
    get(m_rhs, t0)
    get(m_lhs, t2)
    loadConstantOrVariable(size, t0, t1)
    loadConstantOrVariable(size, t2, t0)
end

# The fast path gets the operands in t0 and t1, and leaves them there if it fails.
macro pyBinaryOp(opcodeName, opcodeStruct, fastPath)
    llintOpWithProfile(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, return)
        pyOperands(size, get)
        fastPath(get, dispatch, return, .slow)
    .slow:
        getu(size, opcodeStruct, m_function, t3)
        pyCall()
        return(r0)
    end)
end

# The profile only sees the results that do not come from here.
macro pyIntOp(opcodeName, opcodeStruct, operation)
    pyBinaryOp(opcodeName, opcodeStruct, macro (get, dispatch, return, slow)
        andq t0, t1, t3
        bqb t3, numberTag, slow
        move t0, t3
        operation(t3, t1, slow)
        orq numberTag, t3
        storeVariable(get, m_dst, t3, t1)
        dispatch()
    end)
end

macro pyDivide(rhs, slow, finish)
    if X86_64
        bilteq rhs, 0, slow
        bilt t0, 0, slow
        move rhs, t3
        cdqi
        idivi t3
        finish()
    else
        jmp slow
    end
end

macro pyLoadList(list, butterfly, slow)
    loadb JSCell::m_indexingTypeAndMisc[list], butterfly
    andi IndexingShapeMask | CopyOnWrite, butterfly
    bineq butterfly, ContiguousShape, slow
    loadp JSObjectWithButterfly::m_butterfly[list], butterfly
end

macro pyLoadExactList(list, butterfly, otherwise)
    loadp CodeBlock[cfr], butterfly
    loadp CodeBlock::m_vm[butterfly], butterfly
    loadi VM::pythonListStructure[butterfly], butterfly
    bineq butterfly, JSCell::m_structureID[list], otherwise
    loadp JSObjectWithButterfly::m_butterfly[list], butterfly
end

pyBinaryOp(py_binary, OpPyBinary, macro (get, dispatch, return, slow) end)
pyBinaryOp(py_profile, OpPyProfile, macro (get, dispatch, return, slow) return(t0) end)
pyIntOp(py_add, OpPyAdd, macro (lhs, rhs, slow) baddio rhs, lhs, slow end)
pyIntOp(py_sub, OpPySub, macro (lhs, rhs, slow) bsubio rhs, lhs, slow end)
pyIntOp(py_mul, OpPyMul, macro (lhs, rhs, slow) bmulio rhs, lhs, slow end)
pyIntOp(py_floordiv, OpPyFloordiv, macro (lhs, rhs, slow) pyDivide(rhs, slow, macro () move t0, lhs end) end)
pyIntOp(py_mod, OpPyMod, macro (lhs, rhs, slow) pyDivide(rhs, slow, macro () move t2, lhs end) end)
pyIntOp(py_bitand, OpPyBitand, macro (lhs, rhs, slow) andi rhs, lhs end)
pyIntOp(py_bitor, OpPyBitor, macro (lhs, rhs, slow) ori rhs, lhs end)
pyIntOp(py_bitxor, OpPyBitxor, macro (lhs, rhs, slow) xori rhs, lhs end)
pyIntOp(py_rshift, OpPyRshift, macro (lhs, rhs, slow)
    bia rhs, 31, slow
    rshifti rhs, t0
    move t0, lhs
end)

pyBinaryOp(py_get_item, OpPyGetItem, macro (get, dispatch, return, slow)
    btqnz t0, notCellMask, slow
    bqb t1, numberTag, slow
    zxi2q t1, t2
    pyLoadExactList(t0, t3, .notList)
    biaeq t2, PublicLength[t3], slow
    loadq [t3, t2, 8], t3
    btqz t3, slow
    jmp .found
.notList:
    bbneq JSCell::m_type[t0], constexpr PyTupleType, slow
    biaeq t2, PyFields[t0], slow
    loadq PyTupleItems[t0, t2, 8], t3
.found:
    pyRetain(t3, slow)
    return(t3)
end)

pyBinaryOp(py_unpack, OpPyUnpack, macro (get, dispatch, return, slow)
    btqnz t0, notCellMask, slow
    bbneq JSCell::m_type[t0], constexpr PyTupleType, slow
    bineq t1, PyFields[t0], slow
    pyRetain(t0, slow)
    return(t0)
end)

pyBinaryOp(py_get_global, OpPyGetGlobal, macro (get, dispatch, return, slow)
    loadq PyCellValue[t0], t3
    btqnz t3, .found
    loadq PyCellValue + SlotSize[t0], t3
    btqnz t3, slow
    loadq PyCellValue[t1], t3
    btqz t3, slow
.found:
    pyRetain(t3, slow)
    return(t3)
end)

pyBinaryOp(py_put_global, OpPyPutGlobal, macro (get, dispatch, return, slow)
    loadq PyCellValue[t0], t3
    btqz t3, slow
    branchIfInlineWatchpointSetIsStillValid((constexpr Py::offsetOfGlobalIsConstant)[t0], t3, slow)
    btpnz (constexpr Py::offsetOfGlobalBindings)[t0], slow
    btqnz t1, notCellMask, .isNotLazy
    bbeq JSCell::m_type[t1], constexpr PyLazyImportType, slow
.isNotLazy:
    btbz JSCell::m_flags[t0], PyCounts, slow
    pyCount(PyCellValue[t0], t1, slow)
    storeq t1, PyCellValue[t0]
    writeBarrierOnCellAndValueWithReload(t0, t1, macro () end)
    dispatch()
end)

pyBinaryOp(py_append, OpPyAppend, macro (get, dispatch, return, slow)
    pyLoadList(t0, t3, slow)
    loadi PublicLength[t3], t2
    biaeq t2, VectorLength[t3], slow
    btbnz JSCell::m_flags[t0], PyIsLent, slow
    pyCount([t3, t2, 8], t1, slow)
    storeq t1, [t3, t2, 8]
    addi 1, t2
    storei t2, PublicLength[t3]
    writeBarrierOnCellAndValueWithReload(t0, t1, macro () end)
    dispatch()
end)

pyBinaryOp(py_keyword_callee, OpPyKeywordCallee, macro (get, dispatch, return, slow)
    btqnz t0, notCellMask, slow
    loadStructureWithScratch(t0, t2, t3)
    loadh Structure::m_outOfLineTypeFlags[t2], t2
    btiz t2, 0x8000, slow
    return(t0)
end)

const PyEntryOffset = 4
const PyEntryCell = 8
const PyEntrySize = 16

# Finds the entry for t0. t5 is the cache, then the entry.
macro pyFindEntry(miss)
    btqnz t0, notCellMask, miss
    loadi JSCell::m_structureID[t0], t3
    bieq t3, [t5], .found
    loadp PyEntrySize[t5], t5
    andp ~7, t5
    btpz t5, miss
.loop:
    bieq t3, [t5], .found
    addp PyEntrySize, t5
    btinz [t5], .loop
    btpz PyEntryCell[t5], miss
.found:
end

macro pyGetAttrOp(opcodeName, opcodeStruct, operation, loadType, checkCell)
    llintOpWithMetadata(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, metadata, return)
        metadata(t5, t1)
        get(m_base, t1)
        loadConstantOrVariable(size, t1, t0)
        loadType(get)
        pyFindEntry(.miss)
        loadis PyEntryOffset[t5], t1
        bilteq t1, 0, .notInline
        loadq [t0, t1, 1], t3
    .check:
        btqz t3, .miss
    .found:
        pyRetain(t3, .miss)
    .done:
        valueProfile(size, opcodeStruct, m_valueProfile, t3, t1)
        return(t3)
    .notInline:
        btinz t1, .notInCell
        loadp PyEntryCell[t5], t1
        checkCell(.miss)
        loadq PyCellValue[t1], t3
        btqnz t3, .found
        jmp .slow
    .notInCell:
        btinz t1, 1, .item
        loadp JSObjectWithButterfly::m_butterfly[t0], t3
        loadq [t3, t1, 1], t3
        jmp .check
    .item:
        noti t1
        urshifti 1, t1
        biaeq t1, PyFields[t0], .miss
        loadq PyTupleItems[t0, t1, 8], t3
        jmp .check
    .miss:
        move 0, t1
    .slow:
        move operation, t3
        pyCall()
        move r0, t3
        jmp .done
    end)
end

pyGetAttrOp(py_get_attr, OpPyGetAttr, constexpr Py::Operation::getAttrAtSite, macro (get) end, macro (miss) end)
pyGetAttrOp(py_get_method, OpPyGetMethod, constexpr Py::Operation::getMethodAtSite, macro (get) end, macro (miss) end)
pyGetAttrOp(py_get_super, OpPyGetSuper, constexpr Py::Operation::getSuperAtSite, macro (get) loadVariable(get, m_type, t2) end,
    macro (miss) bpneq t2, (constexpr Py::offsetOfAttributeCellAfter)[t1], miss end)

llintOpWithMetadata(op_py_put_attr, OpPyPutAttr, macro (size, get, dispatch, metadata, return)
    metadata(t5, t1)
    get(m_base, t1)
    loadConstantOrVariable(size, t1, t0)
    get(m_value, t2)
    loadConstantOrVariable(size, t2, t1)
    pyFindEntry(.miss)
    loadis PyEntryOffset[t5], t2
    move t0, t3
    bigt t2, 0, .store
    btiz t2, .slow
    btinz t2, 1, .slow
    loadp JSObjectWithButterfly::m_butterfly[t0], t3
.store:
    btbz JSCell::m_flags[t0], PyCounts, .slow
    pyCount([t3, t2, 1], t1, .slow)
    storeq t1, [t3, t2, 1]
    loadi PyEntryCell[t5], t2
    btiz t2, .stored
    storei t2, JSCell::m_structureID[t0]
.stored:
    writeBarrierOnCellWithReload(t0, macro () end)
    dispatch()
.miss:
    move 0, t5
.slow:
    move t5, t2
    move constexpr Py::Operation::putAttrAtSite, t3
    pyCall()
    dispatch()
end)

op(py_method_call_trampoline, macro ()
    loadp Callee - PrologueStackPointerDelta[sp], t0
    loadp (constexpr Py::offsetOfMethodForm)[t0], t1
    loadp JSFunction::m_executableOrRareData[t1], t5
    loadp ExecutableBase::m_jitCodeForCallWithArityCheck[t5], t4
    btpz t4, _llint_native_call_trampoline
    loadq (constexpr Py::offsetOfMethodSelf)[t0], t2
    loadi PyOwnership[sp], t3
    andi ~PyOwnsThis, t3
    btiz t3, PyOwnsCallee, .unpack
    ori PyOwnsThis, t3
    loadb JSCell::m_flags[t0], t7
    bieq t7, PyCounts + PyOne, .release
    bib t7, 2 * PyOne, _llint_native_call_trampoline
    btiz t7, PyCounts, _llint_native_call_trampoline
    loadb JSCell::m_flags[t1], t6
    biaeq t6, PyFull, _llint_native_call_trampoline
    pyRetain(t2, _llint_native_call_trampoline)
    pyRetain(t1, _llint_native_call_trampoline)
.release:
    subi PyOne, t7
    storeb t7, JSCell::m_flags[t0]
.unpack:
    storei t3, PyOwnership[sp]
    storeq t2, ThisArgumentOffset - PrologueStackPointerDelta[sp]
    storep t1, Callee - PrologueStackPointerDelta[sp]
    loadp FunctionExecutable::m_codeBlockForCall[t5], t0
    storep t0, CodeBlock - PrologueStackPointerDelta[sp]
    jmp t4, JSEntryPtrTag
end)

macro pyMakeCalleeThis(callee)
    storeq callee, ThisArgumentOffset - PrologueStackPointerDelta[sp]
    loadi PyOwnership[sp], t6
    andi ~PyOwnsThis, t6
    btiz t6, PyOwnsCallee, .isBorrowed
    addi PyOwnsThis - PyOwnsCallee, t6
.isBorrowed:
    storei t6, PyOwnership[sp]
end

# The type may have got other code since the call was linked.
op(py_type_call_trampoline, macro ()
    loadp Callee - PrologueStackPointerDelta[sp], t1
    loadp JSFunction::m_executableOrRareData[t1], t5
    btpz t5, (constexpr JSFunction::rareDataTag), .isExecutable
    loadp (FunctionRareData::m_executable - (constexpr JSFunction::rareDataTag))[t5], t5
.isExecutable:
    bbneq JSCell::m_type[t5], FunctionExecutableType, _llint_native_call_trampoline
    loadp ExecutableBase::m_jitCodeForCallWithArityCheck[t5], t4
    btpz t4, .throughMetatype
    loadp FunctionExecutable::m_codeBlockForCall[t5], t0
    storep t0, CodeBlock - PrologueStackPointerDelta[sp]
    jmp t4, JSEntryPtrTag
.throughMetatype:
    pyMakeCalleeThis(t1)
    loadp (constexpr Py::offsetOfTypeCallCell + PtrSize)[t1], t1
    loadp (constexpr Py::offsetOfTypeCallCell)[t1], t1
    loadp PyCellValue[t1], t1
    storep t1, Callee - PrologueStackPointerDelta[sp]
    jmp _llint_native_call_trampoline
end)

op(py_virtual_call_trampoline, macro ()
    btqnz t0, NotCellMask, .slow
    loadb JSCell::m_type[t0], t4
    subi PyCallableType, t4
    btiz t4, .isFunction
    bia t4, constexpr (LastPythonType - PyCallableType), .isForeign
    loadStructureWithScratch(t0, t4, t5)
    loadp Structure::m_cachedPrototypeChainOrPythonType[t4], t4
    loadp (constexpr Py::offsetOfTypeCallCell)[t4], t4
    btpz t4, .slow
    loadq PyCellValue[t4], t4
    btqz t4, .slow
    btqnz t4, NotCellMask, .slow
    bbneq JSCell::m_type[t4], PyCallableType, .slow
    loadp JSFunction::m_executableOrRareData[t4], t5
    btpnz t5, (constexpr JSFunction::rareDataTag), .slow
    bbeq JSCell::m_type[t5], FunctionExecutableType, .keepArguments
    btbnz JSCell::m_flags[t4], PyCounts, .slow
    pyMakeCalleeThis(t0)
    storeq t4, Callee - PrologueStackPointerDelta[sp]
    move t4, t0
.isFunction:
    jumpToFunction(ExecutableBase::m_jitCodeForCallWithArityCheck, FunctionExecutable::m_codeBlockForCall, .slow)
.slow:
    linkFor(_llint_virtual_call)
.isForeign:
    bbneq JSCell::m_type[t0], JSFunctionType, .slow
    functionPrologue()
    storep 0, CodeBlock[cfr]
    loadp CallerFrame[cfr], t1
    loadp CodeBlock[t1], t5
    loadp CodeBlock::m_vm[t5], t5
    move constexpr Py::Operation::callFunctionOfJS, t3
    pyCallOperationOfVM()
    btqz r0, _llint_throw_from_slow_path_trampoline
    jmp .done
.keepArguments: # In a frame like that of a native function.
    loadp ExecutableBase::m_jitCodeForCallWithArityCheck[t5], t3
    btpz t3, .slow
    pyRetain(t4, .slow)
    functionPrologue()
    storep 0, CodeBlock[cfr]
    loadi LowWordOffset + ArgumentCountIncludingThis[cfr], t1
    move t1, t2
    ori 1, t2
    lshiftp 3, t2
    addp CallFrameHeaderSize - CallerFrameAndPCSize, t2
    subp cfr, t2, t2
    move t2, sp
    storeq t1, ArgumentCountIncludingThis - CallerFrameAndPCSize[sp]
    storeq t4, Callee - CallerFrameAndPCSize[sp]
    loadp FunctionExecutable::m_codeBlockForCall[t5], t5
    storep t5, CodeBlock - CallerFrameAndPCSize[sp]
.copy:
    loadq ThisArgumentOffset - SlotSize[cfr, t1, 8], t4
    storeq t4, ThisArgumentOffset - CallerFrameAndPCSize - SlotSize[t2, t1, 8]
    bsubinz 1, t1, .copy
    storeq t0, ThisArgumentOffset - CallerFrameAndPCSize[sp]
    storei PyOwnsCallee, FirstArgumentOffset - CallerFrameAndPCSize[sp]
    call t3, JSEntryPtrTag
    move cfr, sp
    btiz FirstArgumentOffset[cfr], .done
    loadp CallerFrame[cfr], t1
    loadp CodeBlock[t1], t5
    loadp CodeBlock::m_vm[t5], t5
    move constexpr Py::Operation::didCallInstance, t3
    pyCallOperationOfVM()
.done:
    functionEpilogue()
    ret
end)

# A process that runs compiled code has other prologues for JavaScript.
op(py_prologue, macro ()
    jmp _llint_function_for_call_prologue
end)

op(py_arity_check, macro ()
    jmp _llint_function_for_call_arity_check
end)

macro pyEnterFromJS(operation)
    functionPrologue()
    storep 0, CodeBlock[cfr]
    loadp Callee[cfr], t5
    loadp JSCallee::m_scope[t5], t5
    loadp JSGlobalObject::m_vm[t5], t5
    move operation, t3
    pyCallOperationOfVM()
    btqz r0, _llint_throw_from_slow_path_trampoline
    functionEpilogue()
    ret
end

op(py_call_from_js_trampoline, macro ()
    pyEnterFromJS(constexpr Py::Operation::callFromJS)
end)

op(py_construct_from_js_trampoline, macro ()
    pyEnterFromJS(constexpr Py::Operation::constructFromJS)
end)

macro pyTernaryOp(opcodeName, opcodeStruct, fastPath)
    llintOpWithProfile(op_%opcodeName%, opcodeStruct, macro (size, get, dispatch, return)
        pyOperands(size, get)
        get(m_third, t3)
        loadConstantOrVariable(size, t3, t2)
        fastPath(dispatch, .slow)
    .slow:
        getu(size, opcodeStruct, m_function, t3)
        pyCall()
        return(r0)
    end)
end

pyTernaryOp(py_ternary, OpPyTernary, macro (dispatch, slow) end)
pyTernaryOp(py_put_item, OpPyPutItem, macro (dispatch, slow)
    btqnz t0, notCellMask, slow
    bqb t1, numberTag, slow
    pyLoadExactList(t0, t3, slow)
    biaeq t1, PublicLength[t3], slow
    zxi2q t1, t5
    btbnz JSCell::m_flags[t0], PyIsLent, slow
    pyCount([t3, t5, 8], t2, slow)
    storeq t2, [t3, t5, 8]
    writeBarrierOnCellAndValueWithReload(t0, t2, macro () end)
    dispatch()
end)

llintOpWithReturn(op_py_build, OpPyBuild, macro (size, get, dispatch, return)
    get(m_argv, t0)
    lshiftp 3, t0
    addp cfr, t0
    getu(size, OpPyBuild, m_argc, t1)
    getu(size, OpPyBuild, m_function, t3)
    pyCall()
    return(r0)
end)

# The fast path puts the outcome in t3.
macro pyBinaryJumpOp(opcodeName, opcodeStruct, fastPath)
    llintOpWithJump(op_%opcodeName%, opcodeStruct, macro (size, get, jump, dispatch)
        pyOperands(size, get)
        fastPath(.test, .slow)
    .test:
        getu(size, opcodeStruct, m_mask, t2)
        btinz t2, t3, .jump
        dispatch()
    .jump:
        jump(m_targetLabel)
    .slow:
        getu(size, opcodeStruct, m_function, t3)
        pyCall()
        move constexpr Py::JumpIfTrue, t3
        btinz r0, 1, .test
        move constexpr Py::JumpIfFalse, t3
        jmp .test
    end)
end

pyBinaryJumpOp(py_jcompare, OpPyJcompare, macro (test, slow)
    andq t0, t1, t3
    bqb t3, numberTag, slow
    move constexpr Py::JumpIfLess, t3
    bilt t0, t1, test
    move constexpr Py::JumpIfGreater, t3
    bigt t0, t1, test
    move constexpr Py::JumpIfEqual, t3
end)

pyBinaryJumpOp(py_jis, OpPyJis, macro (test, slow)
    move constexpr Py::JumpIfTrue, t3
    bqeq t0, t1, test
    btqnz t1, notCellMask, slow
    bbb JSCell::m_type[t1], ObjectType, slow
    move constexpr Py::JumpIfFalse, t3
end)

macro pyUnaryJumpOp(opcodeName, opcodeStruct, ifTrue, ifFalse)
    llintOpWithJump(op_%opcodeName%, opcodeStruct, macro (size, get, jump, dispatch)
        get(m_condition, t1)
        loadConstantOrVariable(size, t1, t0)
        btqz t0, ~0xf, .test
        bqaeq t0, numberTag, .isInt
        move constexpr Py::Operation::toBool, t3
        pyCall()
    .test:
        btiz t0, 1, .isFalse
    .isTrue:
        ifTrue(jump, dispatch)
    .isInt:
        btinz t0, .isTrue
    .isFalse:
        ifFalse(jump, dispatch)
    end)
end

pyUnaryJumpOp(py_jtrue, OpPyJtrue, macro (jump, dispatch) jump(m_targetLabel) end, macro (jump, dispatch) dispatch() end)
pyUnaryJumpOp(py_jfalse, OpPyJfalse, macro (jump, dispatch) dispatch() end, macro (jump, dispatch) jump(m_targetLabel) end)

llintOpWithJump(op_py_for_iter, OpPyForIter, macro (size, get, jump, dispatch)
    loadVariable(get, m_iterator, t0)
    metadata(size, OpPyForIter, t5, t1)
    loadVariable(get, m_index, t1)
    bqb t1, numberTag, .notIndexed
    loadb JSCell::m_type[t0], t3
    bieq t3, constexpr PyRangeType, .range
    zxi2q t1, t2
    bieq t3, constexpr PyTupleType, .tuple
    pyLoadList(t0, t3, .slow)
    storeb 1, (constexpr Py::IterationKind::List)[t5]
    biaeq t2, PublicLength[t3], .jump
    loadq [t3, t2, 8], t3
    btqz t3, .slow
.found:
    pyRetain(t3, .slow)
    move t3, t0
.increment:
    addq 1, t1
.storeIndex:
    storeVariable(get, m_index, t1, t2)
.storeItem:
    valueProfile(size, OpPyForIter, m_valueProfile, t0, t2)
    storeVariable(get, m_dst, t0, t2)
    dispatch()
.tuple:
    storeb 1, (constexpr Py::IterationKind::Tuple)[t5]
    biaeq t2, PyFields[t0], .jump
    loadq PyTupleItems[t0, t2, 8], t3
    jmp .found
.range:
    storeb 1, (constexpr Py::IterationKind::Range)[t5]
    bqeq t1, (constexpr Py::offsetOfRangeEnd)[t0], .jump
    loadi (constexpr Py::offsetOfRangeStep)[t0], t2
    storei t2, OpPyForIter::Metadata::m_lastStep[t5]
    move t1, t0
    addi t2, t1
    orq numberTag, t1
    jmp .storeIndex
.notIndexed:
    btqz t1, notCellMask, .generator
.slow:
    storeb 1, (constexpr Py::IterationKind::Iterator)[t5]
    move constexpr Py::Operation::forIter, t3
    pyCallWithoutCheck()
    btqz r0, .noItem
    loadVariable(get, m_index, t1)
    bqaeq t1, numberTag, .increment
    jmp .storeItem
.generator:
    storeb 1, OpPyForIter::Metadata::m_sawGenerator[t5]
    jmp .jump
.noItem:
    branchIfException(_llint_throw_from_slow_path_trampoline)
.jump:
    jump(m_targetLabel)
end)

llintOp(op_py_instrument, OpPyInstrument, macro (size, get, dispatch)
    get(m_monitoring, t1)
    loadConstant(size, t1, t0)
    getu(size, OpPyInstrument, m_site, t1)
    move t1, t2
    andi ~3, t2
    loadi (constexpr Py::offsetOfMonitoredUnits)[t0, t2, 1], t2
    btinz t2, .slow
    get(m_previous, t2)
    loadq [cfr, t2, 8], t2
    btqz t2, numberTag, .slow
    orq numberTag, t1
    storeVariable(get, m_previous, t1, t2)
    dispatch()
.slow:
    storePC()
    move constexpr Py::Operation::instrument, t3
    pyCallOperation()
    btqz r0, _llint_throw_from_slow_path_trampoline
    jmp _py_reload_frame_trampoline
end)

# The frame got another code block while r0 was being computed.
macro pyComplete(operation)
    restoreStackPointerAfterCall()
    move operation, t3
    pyCallOperation()
    btqz r0, _llint_throw_from_slow_path_trampoline
    jmp _py_reload_frame_trampoline
end

op(py_complete_instruction_trampoline, macro ()
    pyComplete(constexpr Py::Operation::completeInstruction)
end)

op(py_complete_special_call_trampoline, macro ()
    pyComplete(constexpr Py::Operation::completeSpecialCall)
end)

op(py_complete_substitute_call_trampoline, macro ()
    pyComplete(constexpr Py::Operation::completeSubstituteCall)
end)

op(py_reload_frame_trampoline, macro ()
    restoreStackPointerAfterCall()
    loadp CodeBlock[cfr], PB
    writeBarrierOnCellWithReload(PB, macro () end)
    loadp CodeBlock::m_metadata[PB], metadataTable
    loadp CodeBlock::m_instructionsRawPointer[PB], PB
    loadPC()
    dispatch(0)
end)

llintOp(op_py_poll, OpPyPoll, macro (size, get, dispatch)
    loadp CodeBlock[cfr], t0
    loadp CodeBlock::m_vm[t0], t0
    bpbeq VM::pythonStackLimit[t0], cfr, .done
    move constexpr Py::Operation::poll, t3
    pyCall()
.done:
    dispatch()
end)

llintOp(op_py_copy, OpPyCopy, macro (size, get, dispatch)
    get(m_src, t1)
    loadConstantOrVariable(size, t1, t0)
    storeVariable(get, m_dst, t0, t1)
    pyRetainAndDispatch(dispatch)
end)

llintOp(op_py_get_field, OpPyGetField, macro (size, get, dispatch)
    loadVariable(get, m_base, t1)
    getu(size, OpPyGetField, m_index, t2)
    loadq PyFields[t1, t2, 8], t0
    valueProfile(size, OpPyGetField, m_valueProfile, t0, t1)
    storeVariable(get, m_dst, t0, t1)
    pyRetainAndDispatch(dispatch)
end)

llintOp(op_py_own, OpPyOwn, macro (size, get, dispatch)
    getu(size, OpPyOwn, m_bit, t1)
    loadi FirstArgumentOffset[cfr], t2
    btinz t1, t2, .done
    loadVariable(get, m_value, t0)
    pyRetainAndDispatch(dispatch)
.done:
    dispatch()
end)

llintOp(op_py_store, OpPyStore, macro (size, get, dispatch)
    get(m_src, t1)
    loadConstantOrVariable(size, t1, t2)
    get(m_dst, t1)
    loadq [cfr, t1, 8], t0
    storeq t2, [cfr, t1, 8]
    pyReleaseAndDispatch(dispatch)
end)

llintOp(op_py_release, OpPyRelease, macro (size, get, dispatch)
    loadVariable(get, m_value, t0)
    pyReleaseAndDispatch(dispatch)
end)

llintOp(op_py_unbind, OpPyUnbind, macro (size, get, dispatch)
    loadVariable(get, m_callee, t1)
    btqnz t1, notCellMask, .release
    loadp CodeBlock[cfr], t5
    loadp CodeBlock::m_vm[t5], t5
    loadi JSCell::m_structureID[t1], t2
    bieq t2, VM::pythonFormStructures[t5], .done
    bieq t2, VM::pythonFormStructures + 4[t5], .done
    loadb JSCell::m_type[t1], t2
    bib t2, ObjectType, .release
    bieq t2, constexpr Uint8ArrayType, .release
    subi PyCallableType, t2
    bibeq t2, constexpr (LastPythonType - PyCallableType), .release
    btbz JSCell::m_flags[t1], PyCounts, .done
.release:
    get(m_thisValue, t1)
    loadq [cfr, t1, 8], t0
    storeq ValueUndefined, [cfr, t1, 8]
    pyReleaseAndDispatch(dispatch)
.done:
    dispatch()
end)

llintOpWithJump(op_py_jcounts, OpPyJcounts, macro (size, get, jump, dispatch)
    loadVariable(get, m_condition, t0)
    btqnz t0, notCellMask, .doesNotCount
    bbb JSCell::m_type[t0], ObjectType, .doesNotCount
    jump(m_targetLabel)
.doesNotCount:
    dispatch()
end)

# t0 and t1 are what remains to be done.
llintOp(op_py_leave, OpPyLeave, macro (size, get, dispatch)
    getu(size, OpPyLeave, m_kept, t1)
    andi FirstArgumentOffset[cfr], t1
    getu(size, OpPyLeave, m_owned, t0)
    ori t0, t1
    getu(size, OpPyLeave, m_count, t0)
    loadp CodeBlock[cfr], t2
    loadp CodeBlock::m_vm[t2], t2
    bpbeq VM::pythonFrameKey[t2], cfr, .slow
    bilt t1, 0, .slow
    btiz t0, .arguments
    get(m_spared, t5)
    move -1 - CalleeSaveSpaceAsVirtualRegisters, t2
    subq t0, t2
.local:
    bqeq t2, t5, .nextLocal
    loadq [cfr, t2, 8], t3
    pyRelease(t3, .slow)
.nextLocal:
    addq 1, t2
    bsubinz 1, t0, .local
.arguments:
    btiz t1, .done
    move 1, t5
    move cfr, t2
.highest:
    lshifti 1, t5
    addp SlotSize, t2
    bibeq t5, t1, .highest
    loadq Callee - SlotSize[t2], t3
    pyRelease(t3, .slow)
    urshifti 1, t5
    xori t5, t1
    jmp .arguments
.slow:
    move constexpr Py::Operation::leave, t3
    pyCallWithoutCheck()
.done:
    dispatch()
end)

llintOp(op_py_put_field, OpPyPutField, macro (size, get, dispatch)
    loadVariable(get, m_base, t0)
    get(m_value, t1)
    loadConstantOrVariable(size, t1, t2)
    getu(size, OpPyPutField, m_index, t1)
    btbz JSCell::m_flags[t0], PyCounts, .slow
    loadq PyFields[t0, t1, 8], t3
    pyRelease(t3, .slow)
    storeq t2, PyFields[t0, t1, 8]
    writeBarrierOnCellAndValueWithReload(t0, t2, macro () end)
    dispatch()
.slow:
    move constexpr Py::Operation::putField, t3
    pyCall()
    dispatch()
end)
