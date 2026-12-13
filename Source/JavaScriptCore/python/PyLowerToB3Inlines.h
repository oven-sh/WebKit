#pragma once

#include "PyStaticCode.h"

namespace JSC::FTL {

struct LowerDFGToB3::Python {
    using I = Py::Intrinsic;
    using F = Py::Operation;

    // A value that is computed in several ways.
    struct Cases {
        void doneIf(LValue condition, LValue result, Weight weight = Weight(1), Weight otherWeight = Weight(1))
        {
            results.append(out.anchor(result));
            goOnUnless(condition, continuation, weight, otherWeight);
        }
        void slowIf(LValue condition) { goOnUnless(condition, slow, Weight(0), Weight(1)); }
        void goOnUnless(LValue condition, LBasicBlock target, Weight weight, Weight otherWeight)
        {
            LBasicBlock next = out.newBlock();
            out.branch(condition, target, weight, next, otherWeight);
            out.appendTo(next);
        }
        LValue finish(LValue result, const auto& computeSlowly)
        {
            results.append(out.anchor(result));
            out.jump(continuation);
            out.appendTo(slow, continuation);
            results.append(out.anchor(computeSlowly()));
            out.jump(continuation);
            out.appendTo(continuation, lastNext);
            return out.phi(result->type(), results);
        }
        Output& out;
        LBasicBlock slow { out.newBlock() };
        LBasicBlock continuation { out.newBlock() };
        LBasicBlock lastNext { out.insertNewBlocksBefore(slow) };
        Vector<ValueFromBlock, 4> results { };
    };

    void exitIf(LValue condition, ExitKind kind = PyFailure) { lower.speculate(kind, noValue(), nullptr, condition); }
    LValue word(uint64_t value) { return out.constInt64(value); }
    LValue like(LValue other, int64_t value) { return other->type() == Int32 ? out.constInt32(value) : word(value); }
    LValue any(Edge edge)
    {
        lower.speculate(edge);
        return lower.lowJSValue(edge, ManualOperandSpeculation);
    }
    LValue integer(Edge edge) { return edge.useKind() == Int52RepUse ? lower.lowStrictInt52(edge) : lower.lowInt32(edge); }
    void setInteger(LValue value) { value->type() == Int32 ? lower.setInt32(value) : lower.setStrictInt52(value); }
    TypedPointer at(LValue base, ptrdiff_t offset) { return out.address(heaps.TypedArrayProperties, base, offset); }
    LValue call(const void* function, const Vector<LValue>& arguments)
    {
        lower.callPreflight();
        out.storePtr(lower.m_callFrame, out.absolute(&vm.topCallFrame));
        return out.call(Int64, out.constIntPtr(tagCodePtr<OperationPtrTag>(function)), arguments);
    }
    LValue call(F operation, auto... arguments) { return call(vm.pythonOperations[static_cast<unsigned>(operation)], { arguments... }); }
    LValue attempt(F operation, auto... arguments)
    {
        LValue result = call(Py::attemptOf(operation), { arguments... });
        exitIf(out.isZero64(result));
        return result;
    }

    LValue lifeOf(LValue cell) { return out.load8ZeroExt32(cell, heaps.JSCell_typeInfoFlags); }
    PatchpointValue* newPatchpoint(B3::Type type, LValue value)
    {
        PatchpointValue* patchpoint = out.patchpoint(type);
        patchpoint->append(value, B3::ValueRep::SomeLateRegister);
        patchpoint->append(lower.m_notCellMask, B3::ValueRep::lateReg(GPRInfo::notCellMaskRegister));
        patchpoint->clobber(RegisterSet::macroClobberedGPRs());
        patchpoint->effects = Effects::none();
        patchpoint->effects.controlDependent = true;
        return patchpoint;
    }
    Vector<LValue> unretained(SpeculatedType type)
    {
        Vector<LValue> result;
        for (unsigned i = 0; i < Py::maxPendingRetains; ++i) {
            if (auto& tmp = lower.availabilityMap().m_locals.tmp(i); tmp.hasNode() && Py::mayDieQuietly(tmp.node()) && (lower.provenType(tmp.node()) & type))
                result.appendIfNotContains(any(Edge(tmp.node())));
        }
        return result;
    }
    void count(bool retains, Py::Counting counting, ExitKind kind = PyDeath)
    {
        SpeculatedType type = lower.provenType(node->child1()) | counting.mayBeEmpty * SpecEmpty;
        TRY_VOID(type & Py::SpecCounting);
        LValue ownership = counting.bit ? lower.lowInt32(node->child2()) : nullptr;
        bool isQuiet = !retains && counting.death == counting.IsQuiet;
        auto others = unretained(isQuiet * type & Py::SpecQuickToDie);
        unsigned similarCount = others.size();
        for (LValue other : unretained(isQuiet * Py::SpecCounting))
            others.appendIfNotContains(other);
        PatchpointValue* patchpoint = newPatchpoint(Void, any(node->child1()));
        if (ownership)
            patchpoint->appendSomeRegister(ownership);
        patchpoint->numGPScratchRegisters = 1;
        heaps.decoratePatchpointRead(retains ? &heaps.JSCell_typeInfoFlags : &heaps.root, patchpoint);
        heaps.decoratePatchpointWrite(&heaps.JSCell_typeInfoFlags, patchpoint);
        unsigned first = patchpoint->numChildren();
        patchpoint->appendColdAnys(others);
        unsigned offset = patchpoint->numChildren();
        OSRExitDescriptor* exit = retains || !counting.exits() ? nullptr : lower.appendOSRExitDescriptor(noValue(), nullptr, true);
        if ((patchpoint->effects.exitsSideways = exit))
            patchpoint->appendVectorWithRep(lower.buildExitArguments(exit, lower.m_origin.forExit, noValue()), B3::ValueRep::LateColdAny);
        patchpoint->setGenerator([=, state = &lower.m_ftlState, origin = lower.m_origin, nodeIndex = lower.m_nodeIndexInGraph](CCallHelpers& jit, const StackmapGenerationParams& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            auto slow = Py::emitCounting(jit, state->vm(), retains, counting, params[0].gpr(), counting.bit ? params[2].gpr() : InvalidGPRReg, params.gpScratch(0), type);
            RefPtr<OSRExitHandle> handle = exit ? &exit->emitOSRExitLater(*state, kind, origin, params, nodeIndex, offset).get() : nullptr;
            params.addLatePath([=, done = jit.label()](CCallHelpers& jit) {
                AllowMacroScratchRegisterUsage allowScratch(jit);
                if (exit && counting.death == counting.IsUnexpected)
                    return slow.linkTo(handle->label, &jit);
                slow.link(&jit);
                CCallHelpers::JumpList isUnretained;
                for (unsigned i = first; i < first + similarCount; ++i)
                    params[i].emitRestore(jit, params.gpScratch(0)), isUnretained.append(jit.branchPtr(CCallHelpers::Equal, params[0].gpr(), params.gpScratch(0)));
                if (isQuiet && (type & Py::SpecQuickToDie))
                    Py::branchIfDiesQuickly(jit, state->vm(), params[0].gpr(), params.gpScratch(0)).linkTo(done, &jit);
                isUnretained.link(&jit);
                for (unsigned i = first; i < offset; ++i)
                    params[i].emitRestore(jit, params.gpScratch(0)), jit.store64(params.gpScratch(0), &state->vm().pythonRuntime->unretained[i - first]);
                callOperation(state->vm(), params.unavailableRegisters(), jit, nullptr, retains ? CodePtr<CFunctionPtrTag>(Py::operationRetain) : Py::operationRelease, params.gpScratch(0), params[0].gpr(), CCallHelpers::TrustedImm32(offset - first));
                if (exit)
                    jit.branchTest32(CCallHelpers::NonZero, params.gpScratch(0)).linkTo(handle->label, &jit);
                jit.jump().linkTo(done, &jit);
            });
        });
    }
    LValue takesThis(LValue callee)
    {
        PatchpointValue* patchpoint = newPatchpoint(Int32, callee);
        patchpoint->numGPScratchRegisters = 1;
        heaps.decoratePatchpointRead(&heaps.root, patchpoint);
        patchpoint->setGenerator([&vm = vm](CCallHelpers& jit, const StackmapGenerationParams& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            jit.move(CCallHelpers::TrustedImm32(1), params[0].gpr());
            auto done = Py::branchIfTakesThis(jit, vm, params[1].gpr(), params.gpScratch(0));
            jit.move(CCallHelpers::TrustedImm32(0), params[0].gpr());
            done.link(&jit);
        });
        return patchpoint;
    }
    LValue ifCell(Edge edge, const auto& test)
    {
        LValue value = any(edge);
        Cases cases { out };
        cases.doneIf(out.bitOr(lower.isNotCell(value, lower.provenType(edge)), lower.provenType(edge) & SpecEmpty ? out.isZero64(value) : out.booleanFalse), out.booleanFalse);
        return cases.finish(test(value), [&] { return out.booleanFalse; });
    }

    LValue dictOf(LValue iterator) { return out.load64(iterator, heaps.JSInternalFieldObjectImpl_internalFields[0]); }
    LValue tableOf(LValue dict) { return out.load64(at(dict, OBJECT_OFFSETOF(Py::PyDict, table))); }
    LValue entryAt(LValue table, LValue index) { return out.add(out.add(table, out.shl(word(1), out.load8ZeroExt32(at(table, OBJECT_OFFSETOF(Py::DictTable, log2IndexBytes))))), out.add(out.mul(index, word(sizeof(Py::DictEntry))), word(sizeof(Py::DictTable)))); }

    bool hasSimpleHash(Edge key) { return key.useKind() == Int32Use || key.useKind() == PyTupleUse || key->prediction() == SpecPyCallable || (runtime.hashSeed && lower.abstractValue(key).isType(SpecString)); }
    LValue hashOf(Cases& cases, Edge edge, LValue key)
    {
        if (edge.useKind() == Int32Use) {
            cases.slowIf(out.equal(lower.lowInt32(edge), out.constInt32(-1)));
            return out.signExt32To64(lower.lowInt32(edge));
        }
        if (edge.useKind() == PyTupleUse) {
            LValue cached = out.load64(at(out.add(key, out.shl(out.zeroExtPtr(out.load32(at(key, sizeof(Py::PyObject)))), out.constInt32(3))), sizeof(Py::PyTuple)));
            cases.slowIf(out.isZero64(cached));
            return cached;
        }
        if (edge->prediction() == SpecPyCallable)
            return out.lShr(key, out.constInt32(4));
        LValue hash;
        if (String constant = edge->tryGetString(lower.m_graph); !constant.isEmpty())
            hash = word(constant.impl()->concurrentHash());
        else {
            LValue impl = out.loadPtr(key, heaps.JSString_value);
            cases.slowIf(out.bitOr(out.testNonZeroPtr(impl, word(JSString::isRopeInPointer)), out.equal(impl, out.constIntPtr(StringImpl::empty()))));
            hash = out.zeroExtPtr(out.lShr(out.load32(impl, heaps.StringImpl_hashAndFlags), out.constInt32(StringImpl::s_flagCount)));
            cases.slowIf(out.isZero64(hash));
        }
        hash = out.mul(out.bitXor(hash, word(runtime.hashSeed)), word(Py::hashMultiplier));
        return out.bitXor(hash, out.lShr(hash, out.constInt32(32)));
    }
    // The hash of a function is only a guess.
    void unlessMissing(Cases& cases, LValue isMissing, LValue result) { result && node->child2()->prediction() != SpecPyCallable ? cases.doneIf(isMissing, result) : cases.slowIf(isMissing); }
    TypedPointer valueInDict(Cases& cases, LValue dict, LValue key, LValue ifMissing)
    {
        LValue hash = hashOf(cases, node->child2(), key), table = tableOf(dict), log2Size = out.load8ZeroExt32(at(table, OBJECT_OFFSETOF(Py::DictTable, log2Size)));
        LValue log2Width = out.sub(out.load8ZeroExt32(at(table, OBJECT_OFFSETOF(Py::DictTable, log2IndexBytes))), log2Size), padding = out.neg(out.shl(out.constInt32(8), log2Width));
        LValue index = out.aShr(out.shl(out.load64(at(out.add(table, out.shl(out.bitAnd(hash, out.bitNot(out.shl(word(-1), log2Size))), log2Width)), sizeof(Py::DictTable))), padding), padding);
        cases.slowIf(out.notZero64(out.load64(at(dict, Py::PyDict::absentCellsOffset::get()))));
        unlessMissing(cases, out.equal(index, word(-1)), ifMissing);
        cases.slowIf(out.lessThan(index, out.int64Zero));
        LValue entry = entryAt(table, index);
        cases.slowIf(out.notEqual(out.load64(at(entry, OBJECT_OFFSETOF(Py::DictEntry, key))), key));
        return at(entry, OBJECT_OFFSETOF(Py::DictEntry, value));
    }
    LValue nextKey(Cases& cases, LValue iterator)
    {
        auto field = [&](ptrdiff_t offset) { return out.load64(at(iterator, offset)); };
        LValue dict = dictOf(iterator), position = field(OBJECT_OFFSETOF(Py::PyDictIterator, position)), remaining = field(OBJECT_OFFSETOF(Py::PyDictIterator, remaining));
        cases.slowIf(out.bitOr(out.isZero64(remaining), out.isZero64(dict)));
        cases.slowIf(out.notZero64(out.bitOr(out.load64(at(dict, Py::PyDict::absentCellsOffset::get())), out.bitXor(field(OBJECT_OFFSETOF(Py::PyDictIterator, used)), out.load64(at(dict, OBJECT_OFFSETOF(Py::PyDict, used)))))));
        cases.slowIf(out.aboveOrEqual(position, out.zeroExtPtr(out.load32(at(tableOf(dict), OBJECT_OFFSETOF(Py::DictTable, entryCount))))));
        LValue key = out.load64(at(entryAt(tableOf(dict), position), OBJECT_OFFSETOF(Py::DictEntry, key)));
        cases.slowIf(out.isZero64(key));
        out.store64(out.add(position, word(1)), at(iterator, OBJECT_OFFSETOF(Py::PyDictIterator, position)));
        out.store64(out.sub(remaining, word(1)), at(iterator, OBJECT_OFFSETOF(Py::PyDictIterator, remaining)));
        return key;
    }
    LValue withIntsOrFloats(Cases& cases, LValue a, LValue b, const auto& compute)
    {
        auto toDouble = [&](LValue value) {
            Cases kinds { out };
            LValue bits = out.add(value, lower.m_numberTag), raw = out.bitCast(bits, Double), count = out.sub(out.bitAnd(bits, word(~Py::signBit)), word(JSValue::IntegralFloatBase));
            kinds.doneIf(hasFraction(raw), raw);
            kinds.goOnUnless(lower.isInt32(value), kinds.slow, Weight(1), Weight(1));
            cases.slowIf(out.aboveOrEqual(count, word(Py::firstOddMagnitude)));
            return kinds.finish(out.bitOr(out.intToDouble(count), out.bitAnd(raw, out.constDouble(-0.0))), [&] { return out.intToDouble(out.castToInt32(value)); });
        };
        Cases kinds { out };
        kinds.goOnUnless(lower.isInt32(out.bitAnd(a, b)), kinds.slow, Weight(1), Weight(1));
        LValue left = toDouble(a), real = compute(left, toDouble(b));
        cases.slowIf(out.doubleNotEqualOrUnordered(real, real));
        return kinds.finish(box(real), [&] {
            LValue wide = compute(out.signExt32To64(out.castToInt32(a)), out.signExt32To64(out.castToInt32(b)));
            cases.slowIf(out.notEqual(wide, out.signExt32To64(out.castToInt32(wide))));
            return lower.boxInt32(out.castToInt32(wide));
        });
    }
    bool hasFastPath(F operation)
    {
        switch (operation) {
        case F::dictGetItem: case F::dictGet: case F::dictContains: case F::setContains: case F::dictReplace: return DFG::isCell(node->child1().useKind()) && hasSimpleHash(node->child2());
        case F::add: case F::inPlaceAdd: case F::subtract: case F::inPlaceSubtract: case F::multiply: case F::inPlaceMultiply:
            return node->op() == PyTry && isFullNumberSpeculation(node->child1()->prediction() | node->child2()->prediction());
        default: return operation == F::nextKey;
        }
    }
    LValue fastPath(F operation, Cases& cases, const Vector<LValue>& arguments)
    {
        LValue a = arguments[0], b = arguments[arguments.size() > 1], c = arguments.last();
        switch (operation) {
        case F::dictGetItem: case F::dictGet: return out.load64(valueInDict(cases, a, b, operation == F::dictGet && !c->isInt(0) ? c : nullptr));
        case F::dictContains: return valueInDict(cases, a, b, word(JSValue::ValueFalse)), word(JSValue::ValueTrue);
        case F::dictReplace: {
            TypedPointer slot = valueInDict(cases, a, b, nullptr);
            LValue old = out.load64(slot);
            return out.store64(c, slot), old;
        }
        case F::setContains: {
            LValue entry = out.add(out.load64(at(a, OBJECT_OFFSETOF(Py::PySet, table))), out.shl(out.bitAnd(hashOf(cases, node->child2(), b), out.load64(at(a, OBJECT_OFFSETOF(Py::PySet, mask)))), out.constInt32(4)));
            LValue candidate = out.load64(at(entry, OBJECT_OFFSETOF(Py::SetEntry, key)));
            unlessMissing(cases, out.isZero64(out.bitOr(candidate, out.load64(at(entry, OBJECT_OFFSETOF(Py::SetEntry, hash))))), word(JSValue::ValueFalse));
            cases.slowIf(out.notEqual(candidate, b));
            return word(JSValue::ValueTrue);
        }
        case F::nextKey: return nextKey(cases, a);
        case F::add: case F::inPlaceAdd: return withIntsOrFloats(cases, a, b, [&](LValue x, LValue y) { return out.doubleAdd(x, y); });
        case F::subtract: case F::inPlaceSubtract: return withIntsOrFloats(cases, a, b, [&](LValue x, LValue y) { return out.doubleSub(x, y); });
        default: return withIntsOrFloats(cases, a, b, [&](LValue x, LValue y) { return out.doubleMul(x, y); });
        }
    }

    void call()
    {
        Vector<LValue> arguments;
        lower.m_graph.doToChildren(node, [&](Edge edge) { arguments.append(any(edge)); });
        if (node->flags() & NodeHasVarArgs) {
            if (!lower.m_pythonArguments)
                lower.m_pythonArguments = lower.m_proc.addStackSlot(lower.m_graph.m_parameterSlots * sizeof(JSValue));
            LValue buffer = out.m_block->appendNew<B3::SlotBaseValue>(lower.m_proc, out.origin(), lower.m_pythonArguments);
            for (unsigned i = 0; i < arguments.size(); ++i)
                out.store64(arguments[i], out.address(heaps.variables.atAnyIndex(), buffer, i * sizeof(JSValue)));
            arguments = { buffer, word(arguments.size()), word(node->pyData().payload) };
        } else if (unsigned index = Py::indexOfPayload(node); index < 3) {
            while (arguments.size() <= index)
                arguments.append(LValue(arguments[0]));
            arguments[index] = word(node->pyData().payload);
        }
        auto slowPath = [&] {
            LValue result = call(Py::functionFor(vm, node), arguments);
            if (!Py::neverFails(node))
                node->op() == PyTry || node->op() == PyTryVarargs ? exitIf(out.isZero64(result), Py::exitKindOf(node)) : lower.operationExceptionCheck<EncodedJSValue>(result);
            return result;
        };
        if (!hasFastPath(node->pyData().operation()))
            return lower.setJSValue(slowPath());
        Cases cases { out };
        lower.setJSValue(cases.finish(fastPath(node->pyData().operation(), cases, arguments), slowPath));
    }

    LValue hasFraction(LValue value) { return out.doubleNotEqualAndOrdered(value, out.doubleTrunc(value)); }
    LValue isLarge(LValue magnitude) { return out.below(out.sub(magnitude, word(Py::firstLargeFloat)), word(Py::largeFloatCount)); }
    LValue unbox(Edge edge)
    {
        if (auto number = edge->isConstant() && !lower.m_interpreter.needsTypeCheck(edge) ? Py::unboxFloat(edge->asJSValue()) : std::nullopt)
            return out.constDouble(*number);
        LValue value = lower.lowJSValue(edge, ManualOperandSpeculation);
        SpeculatedType wanted = typeFilterFor(edge.useKind());
        bool mayBeInt = lower.provenType(edge) & (SpecInt32Only | SpecAnyIntAsDouble), wantsInts = wanted & SpecInt32Only;
        Cases cases { out };
        LValue bits = out.add(value, lower.m_numberTag);
        LValue raw = out.bitCast(bits, Double);
        cases.doneIf(mayBeInt && !wantsInts ? hasFraction(raw) : out.doubleEqual(raw, raw), mayBeInt && wantsInts && lower.m_graph.baselineCodeBlockFor(lower.m_origin.semantic)->isPython() ? out.doubleAdd(raw, out.doubleZero) : raw);
        if (mayBeInt && wantsInts)
            cases.doneIf(lower.isInt32(value), out.intToDouble(out.castToInt32(value)));
        LValue magnitude = out.bitAnd(bits, word(~Py::signBit));
        LValue count = out.sub(magnitude, word(JSValue::IntegralFloatBase));
        cases.doneIf(out.below(count, word(Py::firstOddMagnitude)), out.bitOr(out.intToDouble(count), out.bitAnd(raw, out.constDouble(-0.0))));
        cases.slowIf(out.logicalNot(isLarge(magnitude)));
        return cases.finish(raw, [&] {
            LValue result = out.callWithoutSideEffects(Int64, Py::operationUnboxFloat, value, word(wanted));
            if (lower.m_interpreter.needsTypeCheck(edge, wanted))
                lower.typeCheck(jsValueValue(value), edge, wanted, out.equal(result, word(Py::notUnboxed)), BadType);
            return out.bitCast(result, Double);
        });
    }
    LValue box(Edge edge)
    {
        if (edge.useKind() == Int52RepUse)
            return lower.strictInt52ToJSValue(lower.lowStrictInt52(edge));
        return edge->isConstant() ? word(JSValue::encode(Py::boxFloat(edge->asNumber()))) : box(lower.lowDouble(edge));
    }
    LValue box(LValue value)
    {
        Cases cases { out };
        LValue bits = out.bitCast(value, Int64);
        LValue plain = out.sub(bits, lower.m_numberTag);
        cases.doneIf(hasFraction(value), plain);
        LValue magnitude = out.bitAnd(bits, word(~Py::signBit));
        cases.doneIf(out.below(magnitude, word(std::bit_cast<uint64_t>(static_cast<double>(Py::firstOddMagnitude)))),
            out.add(out.add(out.bitXor(bits, magnitude), out.doubleToInt64(out.doubleAbs(value))), word(JSValue::IntegralFloatBase + JSValue::DoubleEncodeOffset)));
        cases.slowIf(out.logicalNot(isLarge(magnitude)));
        return cases.finish(plain, [&] { return out.callWithoutSideEffects(Int64, Py::operationBoxFloat, lower.m_vmValue, value); });
    }

    void allocate()
    {
        bool isMaterialization = node->op() == MaterializeNewInternalFieldObject;
        unsigned count = isMaterialization ? node->objectMaterializationData().m_properties.size() : node->pyFieldCount();
        Vector<LValue, 8> values(count, [&](size_t i) { return isMaterialization ? lower.lowJSValue(lower.m_graph.varArgChild(node, i + 1)) : out.int64Zero; });
        Cases cases { out };
        LValue object = cases.finish(lower.allocateObject<JSFinalObject>(JSInternalFieldObjectImpl<>::offsetOfInternalField(count), node->structure(), out.intPtrZero, cases.slow), [&] {
            return lower.lazySlowPath([=, &vm = vm, structure = node->structure()](const Vector<Location>& locations) -> RefPtr<LazySlowPath::Generator> {
                return createLazyCallGenerator(vm, Py::operationNewFieldObject, locations[0].directGPR(), locations[1].directGPR(), CCallHelpers::TrustedImmPtr(structure.get()), CCallHelpers::TrustedImm32(count));
            }, lower.m_vmValue);
        });
        for (unsigned i = 0; i < count; i += !isMaterialization && node->structure()->typeInfo().type() == PyTupleType ? count - 1 : 1)
            out.store64(values[i], object, heaps.JSInternalFieldObjectImpl_internalFields[isMaterialization ? node->objectMaterializationData().m_properties[i].info() : i]);
        if (node->structure()->typeInfo().type() == PyDictType)
            out.storePtr(out.constIntPtr(Py::emptyDictTable), at(object, OBJECT_OFFSETOF(Py::PyDict, table)));
        if (node->structure()->typeInfo().type() == PyCallableType)
            out.storePtr(object, object, heaps.JSInternalFieldObjectImpl_internalFields[PY_FIELD(PyCallee, function)]);
        lower.mutatorFence();
        lower.setJSValue(object);
    }

    LValue divide(LValue a, LValue b, bool wantsRemainder)
    {
        bool isWide = a->type() == Int64;
        exitIf(out.equal(b, like(b, 0)));
        if (!b->hasInt() || b->asInt() == -1)
            exitIf(out.equal(a, like(a, isWide ? Py::minInt52 : INT_MIN)), isWide ? Int52Overflow : Overflow);
        LValue quotient = out.div(a, b);
        LValue remainder = b->hasInt() || !wantsRemainder ? out.sub(a, out.mul(quotient, b)) : out.mod(a, b);
        LValue mismatch = out.aShr(b->hasInt() && b->asInt() > 0 ? remainder : out.select(out.equal(remainder, like(a, 0)), remainder, out.bitXor(remainder, b)), out.constInt32(isWide ? 63 : 31));
        return wantsRemainder ? out.add(remainder, out.bitAnd(b, mismatch)) : out.add(quotient, mismatch);
    }
    LValue shiftLeft(LValue value, LValue count)
    {
        bool isWide = value->type() == Int64;
        LValue padded = out.add(count, out.constInt32(isWide ? 12 : 0));
        exitIf(out.aboveOrEqual(count, out.constInt32(isWide ? 52 : 32)), isWide ? Int52Overflow : Overflow);
        exitIf(out.notEqual(out.aShr(out.shl(value, padded), padded), value), isWide ? Int52Overflow : Overflow);
        return out.shl(value, count);
    }
    LValue shiftRight(LValue value, LValue count)
    {
        LValue limit = out.constInt32(value->type() == Int64 ? 63 : 31);
        exitIf(out.lessThan(count, out.int32Zero));
        return out.aShr(value, out.select(out.lessThan(count, limit), count, limit));
    }
    LValue rangeLength(LValue start, LValue stop, LValue step)
    {
        exitIf(out.isZero64(step));
        LValue isNegative = out.lessThan(step, out.int64Zero);
        LValue distance = out.select(isNegative, out.sub(start, stop), out.sub(stop, start));
        LValue stride = out.select(isNegative, out.neg(step), step);
        LValue result = out.div(out.add(out.select(out.greaterThan(distance, out.int64Zero), distance, out.int64Zero), out.sub(stride, word(1))), stride);
        exitIf(out.above(result, word(INT_MAX)), Overflow);
        return out.castToInt32(result);
    }
    LValue isInterrupted()
    {
        LValue address = out.constIntPtr(&lower.vm().pythonStackLimit);
        PatchpointValue* load = out.patchpoint(Int64);
        load->appendSomeRegister(address);
        load->setGenerator([](CCallHelpers& jit, const StackmapGenerationParams& params) { jit.load64(CCallHelpers::Address(params[1].gpr()), params[0].gpr()); });
        load->effects = Effects::none();
        load->effects.writesLocalState = true;
        return out.lessThan(load, out.int64Zero);
    }
    LValue typeOfInstance(Cases& cases, LValue value)
    {
        cases.slowIf(lower.isNotCell(value, lower.provenType(node->child1())));
        cases.slowIf(lower.isNotType(value, PyInstanceType));
        return out.load64(lower.loadStructure(value), heaps.Structure_pythonType);
    }

    void intrinsic(I kind, uint64_t payload, Edge a, Edge b, Edge c)
    {
        switch (kind) {
        case I::FloorDivide: case I::WideFloorDivide: return setInteger(divide(integer(a), integer(b), false));
        case I::Remainder: case I::WideRemainder: return setInteger(divide(integer(a), integer(b), true));
        case I::LeftShift: case I::WideLeftShift: return setInteger(shiftLeft(integer(a), integer(b)));
        case I::RightShift: case I::WideRightShift: return setInteger(shiftRight(integer(a), integer(b)));
        case I::WideBitAnd: return setInteger(out.bitAnd(integer(a), integer(b)));
        case I::WideBitOr: return setInteger(out.bitOr(integer(a), integer(b)));
        case I::WideBitXor: return setInteger(out.bitXor(integer(a), integer(b)));
        case I::WrapIndex: return setInteger(out.add(integer(a), out.bitAnd(out.aShr(integer(a), out.constInt32(31)), integer(b))));
        case I::RangeLength: return setInteger(rangeLength(out.signExt32To64(integer(a)), out.signExt32To64(integer(b)), out.signExt32To64(integer(c))));
        case I::FloatFunction: {
            LValue x = lower.lowDouble(a), y = lower.lowDouble(b);
            auto call = [&] {
                LValue result = out.callWithoutSideEffects(Double, reinterpret_cast<double (*)(double, double)>(payload), x, y);
                return exitIf(out.doubleGreaterThanOrUnordered(out.doubleAbs(result), out.constDouble(DBL_MAX))), result;
            };
            if (payload != std::bit_cast<uintptr_t>(&Py::floatPower) || !y->hasDouble() || (y->asDouble() != 2 && y->asDouble() != 0.5))
                return lower.setDouble(call());
            using Shortcut = Py::PowerShortcut;
            LValue root = y->asDouble() == 2 ? x : out.doubleSqrt(x), square = out.doubleMul(root, root), result = root == x ? square : root, high = out.bitAnd(root, out.constDouble(std::bit_cast<double>(Shortcut::highHalf)));
            LValue error = out.doubleAdd(out.doubleSub(out.doubleMul(high, high), square), out.doubleMul(out.doubleSub(root, high), out.doubleAdd(high, root)));
            if (root != x)
                error = out.doubleDiv(out.doubleSub(out.doubleSub(x, square), error), out.doubleAdd(root, root));
            Cases cases { out };
            cases.slowIf(out.doubleNotEqualOrUnordered(out.doubleAdd(result, out.doubleMul(error, out.constDouble(Shortcut::margin))), result));
            cases.slowIf(out.aboveOrEqual(out.sub(out.lShr(out.bitCast(result, Int64), out.constInt32(52)), word(Shortcut::firstExponent)), word(Shortcut::exponentCount)));
            return lower.setDouble(cases.finish(result, call));
        }
        case I::FloatMin: case I::FloatMax: {
            LValue first = lower.lowDouble(a), second = lower.lowDouble(b);
            return lower.setDouble(out.select(kind == I::FloatMin ? out.doubleLessThan(second, first) : out.doubleGreaterThan(second, first), second, first));
        }
        case I::FreshNaN: {
            LValue value = lower.lowDouble(a);
            Cases cases { out };
            cases.slowIf(out.doubleNotEqualOrUnordered(value, value));
            return lower.setDouble(cases.finish(value, [&] {
                LValue identity = out.add(out.load64(out.absolute(&runtime.lastNaNIdentity)), word(1));
                out.store64(identity, out.absolute(&runtime.lastNaNIdentity));
                return out.bitCast(out.bitOr(out.bitAnd(out.bitCast(value, Int64), word(-JSValue::QuietNaNBit)), identity), Double);
            }));
        }
        case I::CheckTrue: case I::CheckFalse: return exitIf(kind == I::CheckTrue ? out.logicalNot(lower.lowBoolean(a)) : lower.lowBoolean(a), Py::exitKindOf(node));
        case I::HasDefinition: return lower.setBoolean(out.equal(out.load64(at(any(a), OBJECT_OFFSETOF(Py::PyBuiltin, def))), word(payload)));
        case I::TupleStorage: return lower.setStorage(out.addPtr(any(a), sizeof(Py::PyTuple)));
        case I::LoadSize: {
            LValue size = out.load64(at(any(a), payload));
            exitIf(out.above(size, word(INT_MAX)));
            return setInteger(out.castToInt32(size));
        }
        case I::LoadByte: case I::StoreByte: {
            LValue base = any(a), index = out.zeroExtPtr(integer(b));
            exitIf(out.aboveOrEqual(index, out.load64(out.address(heaps.JSArrayBufferView_length, base, OBJECT_OFFSETOF(Py::PyByteView, byteCount)))), OutOfBounds);
            TypedPointer address = at(out.add(out.loadPtr(base, heaps.JSArrayBufferView_vector), index), 0);
            if (kind == I::LoadByte)
                return setInteger(out.load8ZeroExt32(address));
            exitIf(out.above(integer(c), out.constInt32(255)));
            return void(out.store32As8(integer(c), address));
        }
        case I::LoadInt: case I::LoadWideInt: case I::LoadFloat: case I::StoreNumber: {
            Py::TypeCode type { payload };
            LValue base = any(a), index = out.zeroExtPtr(integer(b));
            auto within = [&](LValue value, int64_t min, uint64_t range) { return exitIf(out.above(out.sub(value, word(min)), word(range))), value; };
            auto unlessNaN = [&](LValue value) { return exitIf(out.doubleNotEqualOrUnordered(value, value)), value; };
            exitIf(out.notEqual(out.load8ZeroExt32(at(base, OBJECT_OFFSETOF(Py::PyArrayFields, code))), out.constInt32(payload)), BadCache);
            exitIf(out.aboveOrEqual(index, out.load64(at(base, OBJECT_OFFSETOF(Py::PyArrayFields, size)))), OutOfBounds);
            TypedPointer address = out.address(heaps.indexedDoubleProperties.atAnyIndex(), out.add(out.load64(at(base, Py::PyArrayFields::storageOffset::get())), out.shl(index, out.constInt32(type.log2Size()))), sizeof(Py::PyBytes));
            if (kind == I::LoadFloat)
                return lower.setDouble(unlessNaN(payload == 'd' ? out.loadDouble(address) : out.floatToDouble(out.loadFloat(address))));
            if (kind == I::StoreNumber) {
                LValue value = payload == 'd' ? unlessNaN(lower.lowDouble(c)) : within(integer(c), type.min(), type.range());
                return void(type.log2Size() == 3 ? out.store(value, address) : out.store(out.castToInt32(value), address, std::array { Output::Store32As8, Output::Store32As16, Output::Store32 }[type.log2Size()]));
            }
            LValue value = out.load(address, std::array { Output::Load8ZeroExt32, Output::Load8SignExt32, Output::Load16ZeroExt32, Output::Load16SignExt32, Output::Load32, Output::Load32, Output::Load64, Output::Load64 }[type.log2Size() * 2 + type.isSigned()]);
            if (type.log2Size() < 2 || payload == 'i')
                return setInteger(value);
            int64_t max = kind == I::LoadInt ? INT32_MAX : Py::maxInt52;
            value = within(payload == 'I' ? out.zeroExtPtr(value) : value, type.isSigned() * ~max, max - type.isSigned() * ~max);
            return setInteger(kind == I::LoadInt ? out.castToInt32(value) : value);
        }
        case I::HasSameBits: return lower.setBoolean(out.equal(any(a), any(b)));
        case I::LastValue: return lower.setJSValue(out.load64(at(entryAt(tableOf(dictOf(any(a))), out.load64(at(any(a), OBJECT_OFFSETOF(Py::PyDictIterator, position)))), -sizeof(JSValue))));
        case I::ListPop: {
            LValue storage = lower.lowStorage(b), length = out.load32(storage, heaps.Butterfly_publicLength);
            exitIf(out.isZero32(length));
            length = out.sub(length, out.int32One);
            TypedPointer last = out.baseIndex(heaps.indexedContiguousProperties, storage, out.zeroExtPtr(length));
            LValue result = out.load64(last);
            exitIf(out.isZero64(result));
            out.store64(out.int64Zero, last);
            out.store32(length, storage, heaps.Butterfly_publicLength);
            return lower.setJSValue(result);
        }
        case I::ListAppend: {
            LValue list = any(a), item = any(b), storage = lower.lowStorage(c), length = out.load32(storage, heaps.Butterfly_publicLength);
            Cases cases { out };
            cases.slowIf(out.aboveOrEqual(length, out.load32(storage, heaps.Butterfly_vectorLength)));
            out.store64(item, out.baseIndex(heaps.indexedContiguousProperties, storage, out.zeroExtPtr(length)));
            out.store32(out.add(length, out.int32One), storage, heaps.Butterfly_publicLength);
            return void(cases.finish(item, [&] { return attempt(F::moveToList, list, item); }));
        }
        case I::SwapHandledException: {
            LValue old = out.load64(out.absolute(&runtime.handledException));
            out.store64(any(a), out.absolute(&runtime.handledException));
            return lower.setJSValue(out.select(out.isZero64(old), word(JSValue::ValueUndefined), old));
        }
        case I::NextBirth: {
            LValue old = out.load64(out.absolute(&runtime.birthCount));
            out.store64(out.add(old, out.constInt64(1)), out.absolute(&runtime.birthCount));
            return lower.setJSValue(old);
        }
        case I::CheckNoInterrupt: return exitIf(isInterrupted(), PyInterrupt);
        case I::IsInterrupted: return lower.setBoolean(isInterrupted());
        case I::Hold: case I::Expect: RELEASE_ASSERT_NOT_REACHED();
        case I::CheckAtom: return exitIf(ifCell(a, [&](LValue cell) { return out.logicalNot(lower.isType(cell, JSTypeRange { StringType, SymbolType })); }), BadType);
        case I::CheckFlags: return exitIf(ifCell(a, [&](LValue cell) { return out.equal(out.bitAnd(lifeOf(cell), out.constInt32(payload | CountsReferences)), out.constInt32(payload)); }), BadCache);
        case I::CheckNotLazy: return exitIf(ifCell(a, [&](LValue cell) { return lower.isType(cell, PyLazyImportType); }), TDZFailure);
        case I::CheckMode: {
            LValue view = any(a);
            Cases cases { out };
            cases.slowIf(out.logicalNot(lower.isCellWithType(view, *JSCastingHelpers::InheritsTraits<JSArrayBufferView>::typeRange, SpecTypedArrayView | SpecDataViewObject, lower.provenType(a))));
            return exitIf(cases.finish(out.testNonZero32(out.load8ZeroExt32(view, heaps.JSArrayBufferView_mode), out.constInt32(payload >> 8)), [&] { return out.booleanFalse; }), Py::exitKindOf(node));
        }
        case I::CheckNotOverloaded: {
            auto op = Py::Operator::from(payload);
            LValue left = any(a), right = b ? any(b) : left;
            auto isOdd = [&](LValue cell) { return op.handlesResults() && !op.asksBase() ? lower.isObject(cell) : out.testNonZero32(lifeOf(cell), out.constInt32(MayOverrideGetPrototype)); };
            Cases cases { out };
            if (op.kind >= op.Test) {
                cases.doneIf(out.logicalNot(ifCell(a, isOdd)), out.booleanFalse);
                cases.slowIf(lower.isType(left, ProxyObjectType));
                LValue structure = lower.loadStructure(left), type = out.load64(structure, heaps.Structure_pythonType), flags = out.load16ZeroExt32(structure, heaps.Structure_outOfLineTypeFlags);
                cases.slowIf(out.testNonZero32(flags, out.constInt32(IsBelowPython >> numberOfInlineBits)));
                cases.doneIf(out.testIsZero32(flags, out.constInt32(IsPythonObject >> numberOfInlineBits)), out.booleanFalse);
                cases.slowIf(out.isNull(type));
                cases.slowIf(out.notZero64(out.load64(at(type, Py::offsetOfTypeBoolSlot))));
            } else if (op.asksBase()) {
                cases.doneIf(out.logicalNot(ifCell(op.kind == op.ToKey ? b : a, isOdd)), out.booleanFalse);
                cases.slowIf(out.testNonZero32(out.load16ZeroExt32(lower.loadStructure(op.kind == op.ToKey ? right : left), heaps.Structure_outOfLineTypeFlags), out.constInt32((IsPythonObject | IsBelowPython) >> numberOfInlineBits)));
            } else
                cases.slowIf(ifCell(a, isOdd)), b ? cases.slowIf(ifCell(b, isOdd)) : void();
            return exitIf(cases.finish(out.booleanFalse, [&] { return out.notZero64(out.call(Int64, out.operation(Py::operationMayOverload), left, right, out.constInt32(payload))); }), PyOverload);
        }
        case I::Retain: case I::Release: return count(kind == I::Retain, payload);
        case I::Borrow: return count(false, payload, PyLastReference);
        case I::HasToSettle: return lower.setBoolean(out.load8ZeroExt32(out.address(heaps.JSCell_typeInfoFlags, out.constIntPtr(&vm.pythonHasToSettle), 0)));
        case I::HasFrameObject: return lower.setBoolean(out.belowOrEqual(out.loadPtr(out.absolute(&vm.pythonFrameKey)), out.addPtr(lower.m_callFrame, -static_cast<int>(payload))));
        case I::IsCounting: case I::IsSpecial: return lower.setBoolean(ifCell(a, [&](LValue cell) { return kind == I::IsCounting ? lower.isObject(cell) : out.testNonZero32(lifeOf(cell), out.constInt32(payload)); }));
        case I::OrNone: return lower.setJSValue(out.select(lower.lowBoolean(b), payload ? any(a) : word(JSValue::ValueUndefined), payload ? word(JSValue::ValueUndefined) : any(a)));
        case I::Lend: {
            LValue isPrivate = ifCell(a, [&](LValue cell) { return out.equal(out.bitAnd(lifeOf(cell), out.constInt32(CountsReferences | Py::Life::isLent)), out.constInt32(CountsReferences)); });
            Cases cases { out };
            cases.slowIf(isPrivate);
            return void(cases.finish(isPrivate, [&] { return exitIf(out.isZero64(out.call(Int64, out.operation(Py::operationLend), any(a))), BadCache), isPrivate; }));
        }
        case I::IsUnique: return lower.setBoolean(std::ranges::fold_left(unretained(SpecPyTuple), out.equal(lifeOf(any(a)), out.constInt32(Py::Life::newborn)), [&](LValue result, LValue other) { return out.bitAnd(result, out.notEqual(any(a), other)); }));
        case I::TakesThis: return lower.setBoolean(takesThis(any(a)));
        case I::SetCount: return void(out.store32As8(out.constInt32(CountsReferences | payload * Py::Life::one), any(a), heaps.JSCell_typeInfoFlags));
        case I::ExitAtRandom: {
            LValue count = out.sub(out.load32(out.absolute(&runtime.checksUntilExit)), out.int32One);
            out.store32(count, out.absolute(&runtime.checksUntilExit));
            return exitIf(out.lessThan(count, out.int32Zero), PyStress);
        }
        case I::CheckNoSurrogates: {
            LValue string = any(a), fiber = out.loadPtr(string, heaps.JSString_value);
            Cases flags { out };
            flags.slowIf(out.testNonZeroPtr(fiber, word(JSString::isRopeInPointer)));
            LValue isWide = out.testIsZero32(flags.finish(out.load32(fiber, heaps.StringImpl_hashAndFlags), [&] { return out.castToInt32(fiber); }), out.constInt32(StringImpl::flagIs8Bit()));
            Cases cases { out };
            cases.slowIf(isWide);
            return void(cases.finish(string, [&] {
                lower.callPreflight();
                exitIf(out.isZero64(out.call(Int64, out.operation(Py::operationHasNoSurrogates), lower.m_vmValue, string)), Py::exitKindOf(node));
                return string;
            }));
        }
        case I::IsSame: {
            LValue first = any(a), second = any(b), difference = out.bitXor(first, second);
            Cases cases { out };
            cases.slowIf(out.equal(difference, word(JSValue::UndefinedTag)));
            cases.slowIf(lower.isNumber(difference));
            return lower.setBoolean(cases.finish(out.isZero64(difference), [&] { return lower.unboxBoolean(call(F::is, first, second)); }));
        }
        case I::IsTrue: {
            LValue value = any(a);
            Cases cases { out };
            cases.doneIf(out.testIsZero64(value, word(~0xfULL)), lower.unboxBoolean(value));
            LValue type = typeOfInstance(cases, value);
            cases.slowIf(out.notZero64(out.bitOr(out.load64(at(type, OBJECT_OFFSETOF(Py::PyType, nb_bool))), out.load64(at(type, OBJECT_OFFSETOF(Py::PyType, mp_length))))));
            return lower.setBoolean(cases.finish(out.booleanTrue, [&] { return lower.unboxBoolean(attempt(F::toBool, value)); }));
        }
        case I::TypeOf: {
            LValue value = any(a);
            Cases cases { out };
            return lower.setJSValue(cases.finish(out.load64(at(typeOfInstance(cases, value), OBJECT_OFFSETOF(Py::PyType, face))), [&] { return call(F::borrowType, value); }));
        }
        }
    }

    LowerDFGToB3& lower;
    DFG::Node* node { lower.m_node };
    Output& out { lower.m_out };
    AbstractHeapRepository& heaps { lower.m_heaps };
    VM& vm { lower.vm() };
    Py::Runtime& runtime { *vm.pythonRuntime };
};

void LowerDFGToB3::compilePython()
{
    Python python { *this };
    switch (m_node->op()) {
    case DoubleRep: return setDouble(python.unbox(m_node->child1()));
    case DFG::ValueRep: return setJSValue(python.box(m_node->child1()));
    case PutStack: return void(m_out.store64(python.box(m_node->child1()), addressFor(m_node->stackAccessData()->machineLocal)));
    case NewInternalFieldObject: case MaterializeNewInternalFieldObject: return python.allocate();
    case PyIntrinsic: return python.intrinsic(m_node->pyData().intrinsic(), m_node->pyData().payload, m_node->child1(), m_node->child2(), m_node->child3());
    default: return python.call();
    }
}

LValue LowerDFGToB3::isPlainNumber(LValue jsValue, SpeculatedType type)
{
    if (!m_graph.m_decodesPythonFloats)
        return isNumber(jsValue, type);
    LValue top = m_out.bitAnd(m_out.add(m_out.lShr(jsValue, m_out.constInt32(JSValue::DoubleEncodeOffsetBit)), m_out.constInt64(1)), m_out.constInt64(0x3fff));
    return m_out.bitAnd(isNumber(jsValue, type), m_out.belowOrEqual(top, m_out.constInt64(0x7ff << 3 | 1)));
}

LValue LowerDFGToB3::unboxPlainDouble(LValue jsValue)
{
    LValue bits = m_out.add(jsValue, m_numberTag), result = m_out.bitCast(bits, Double);
    Python::Cases cases { m_out };
    cases.slowIf(m_out.doubleNotEqualOrUnordered(result, result));
    return cases.finish(result, [&] {
        speculate(PyPayload, noValue(), nullptr, m_out.notZero64(m_out.shl(bits, m_out.constInt32(13))));
        return result;
    });
}

LValue LowerDFGToB3::decodePythonFloat(LValue bits)
{
    Python::Cases cases { m_out };
    cases.slowIf(m_out.doubleNotEqualOrUnordered(m_out.bitCast(bits, Double), m_out.bitCast(bits, Double)));
    return cases.finish(bits, [&] {
        PatchpointValue* patchpoint = m_out.patchpoint(Int64);
        patchpoint->appendSomeRegister(bits);
        patchpoint->numFPScratchRegisters = 1;
        patchpoint->effects = Effects::none();
        patchpoint->clobber(RegisterSet::macroClobberedGPRs());
        patchpoint->setGenerator([](CCallHelpers& jit, const StackmapGenerationParams& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            jit.move(params[1].gpr(), params[0].gpr());
            jit.move64ToDouble(params[0].gpr(), params.fpScratch(0));
            jit.decodeBoxedNaN(params[0].gpr(), params.fpScratch(0));
        });
        return patchpoint;
    });
}

void LowerDFGToB3::speculatePython(Edge edge)
{
    if (!isPyFloat(edge.useKind())) {
        LValue cell = lowCell(edge);
        FTL_TYPE_CHECK(jsValueValue(cell), edge, typeFilterFor(edge.useKind()), isNotType(cell, edge.useKind() == PyTupleUse ? PyTupleType : edge.useKind() == PyDictUse ? PyDictType : edge.useKind() == PyRangeUse ? PyRangeType : PyCallableType));
    } else if (m_interpreter.needsTypeCheck(edge))
        Python { *this }.unbox(edge);
}

} // namespace JSC::FTL
