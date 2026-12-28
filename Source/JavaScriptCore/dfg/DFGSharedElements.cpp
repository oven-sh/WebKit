/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedElements.h"

#if ENABLE(DFG_JIT)

#include "CommonSlowPaths.h"
#include "DFGGraph.h"
#include "DFGPhase.h"
#include "DFGSlowPathGenerator.h"
#include "DFGSpeculativeJIT.h"
#include "ElementAssembler.h"
#include "FrameTracers.h"
#include "JSArrayIterator.h"
#include "JSCInlines.h"
#include "JSSentinel.h"
#include "ThreadRestriction.h"

IGNORE_WARNINGS_BEGIN("frame-address")

namespace JSC::DFG {

SharedElementAccess SharedElementAccess::of(Node* node)
{
    return std::bit_cast<SharedElementAccess>(node->sharedElementAccessWord());
}

SpeculatedType SharedElementAccess::resultType() const
{
    switch (kind) {
    case Kind::Length:
        return SpecInt32Only;
    case Kind::Has:
        return SpecBoolean;
    case Kind::Put:
    case Kind::PutDirect:
        return SpecNone;
    case Kind::Push:
        return SpecBytecodeNumber;
    case Kind::Get:
    case Kind::Pop:
    case Kind::Next:
        break;
    }
    if (doesAnything() || (shape != Int32Shape && shape != DoubleShape))
        return SpecHeapTop;
    SpeculatedType type = shape == Int32Shape ? SpecInt32Only : SpecDoubleReal;
    if (miss == Miss::GivesUndefined)
        type |= givesDouble ? SpecDoublePureNaN : SpecOther;
    return type;
}

// Whatever went wrong, these make the next compilation choose a more general form.
ExitKind SharedElementAccess::exitKind() const
{
    if (!hasIndex())
        return ExoticObjectMode;
    return miss == Miss::GivesUndefined ? NegativeIndex : LoadFromHole;
}

void SharedElementAccess::dump(PrintStream& out) const
{
    out.print(kind, "+"_s, IndexingTypeDump(shape), "+"_s, miss);
}

MacroAssembler::JumpList SharedElementAccess::emit(MacroAssembler& jit, VM& vm, GPRReg object, GPRReg index, GPRReg bits, GPRReg result, GPRReg scratch1, GPRReg scratch2) const
{
    if (shape == NoIndexingShape && kind != Kind::Length)
        return jit.jump();

    MacroAssembler::JumpList failed;
    switch (kind) {
    case Kind::Length:
    case Kind::Push:
        failed = kind == Kind::Length ? ElementAssembler::loadLength(jit, object, result, scratch1) : ElementAssembler::push(jit, shape, object, bits, result, scratch1);
        jit.or64(MacroAssembler::TrustedImm64(JSValue::NumberTag), result);
        return failed;
    case Kind::Get:
        return ElementAssembler::loadElement(jit, shape, object, index, result, scratch1, scratch2);
    case Kind::Pop:
        return ElementAssembler::pop(jit, shape, object, result, scratch1, scratch2);
    case Kind::Has:
        failed = ElementAssembler::loadElement(jit, shape, object, index, result, scratch1, scratch2);
        break;
    case Kind::Put:
    case Kind::PutDirect:
        failed = ElementAssembler::storeElement(jit, shape, doesAnything() ? ElementAssembler::Bound::Vector : ElementAssembler::Bound::Length, object, index, bits, scratch1, scratch2, [&](GPRReg gpr) {
            jit.move(MacroAssembler::TrustedImmPtr(&vm), gpr);
        });
        break;
    case Kind::Next:
        RELEASE_ASSERT_NOT_REACHED();
    }
    jit.move(MacroAssembler::TrustedImm32(JSValue::ValueTrue), result);
    return failed;
}

static JSValue getSharedElementWithoutEffects(JSGlobalObject* globalObject, JSObject* object, int32_t index, SharedElementAccess access)
{
    if (index < 0)
        return { };
    SharedCellLocker locker { object };
    if (access.shape != NoIndexingShape && (object->indexingType() & IndexingShapeMask) != access.shape)
        return { };
    if (JSValue element = object->tryGetIndexQuickly(static_cast<unsigned>(index)))
        return access.shape == DoubleShape ? jsDoubleNumber(element.asNumber()) : element;
    if (access.miss == SharedElementAccess::Miss::Exits || hasAnyArrayStorage(object->indexingType()) || !globalObject->isOriginalArrayStructure(object->structure()) || !globalObject->arrayPrototypeChainIsSane())
        return { };
    return access.givesDouble ? jsNaN() : jsUndefined();
}

static JSValue accessSharedElements(JSGlobalObject* globalObject, VM& vm, JSObject* object, int32_t index, int64_t bits, SharedElementAccess access)
{
    using enum SharedElementAccess::Kind;
    auto value = [&] { return access.shape == DoubleShape ? jsDoubleNumber(std::bit_cast<double>(bits)) : JSValue::decode(bits); };
    auto name = [&] { return Identifier::from(vm, index); };

    switch (access.kind) {
    case Length: {
        JSValue length = jsNumber(object->getArrayLength());
        return length.isInt32() && !isRestrictedToThread(object) ? length : JSValue();
    }
    case Get:
        if (!access.doesAnything())
            return getSharedElementWithoutEffects(globalObject, object, index, access);
        return index < 0 ? object->get(globalObject, name()) : object->get(globalObject, static_cast<unsigned>(index));
    case Has:
        if (!access.doesAnything())
            return getSharedElementWithoutEffects(globalObject, object, index, access) ? jsBoolean(true) : JSValue();
        return jsBoolean(index < 0 ? object->hasProperty(globalObject, name()) : object->hasProperty(globalObject, static_cast<unsigned>(index)));
    case Put:
    case PutDirect:
        if (!access.doesAnything())
            return index >= 0 && object->tryOverwriteElement(vm, index, value()) ? jsUndefined() : JSValue();
        if (index < 0) {
            PutPropertySlot slot(object, access.isStrict);
            if (access.kind == PutDirect)
                CommonSlowPaths::putDirectWithReify(vm, globalObject, object, name(), value(), slot);
            else
                JSValue(object).putInline(globalObject, name(), value(), slot);
        } else if (access.kind == PutDirect)
            object->putDirectIndex(globalObject, static_cast<unsigned>(index), value(), 0, access.isStrict ? PutDirectIndexShouldThrow : PutDirectIndexShouldNotThrow);
        else
            object->putByIndexInline(globalObject, static_cast<unsigned>(index), value(), access.isStrict);
        return jsUndefined();
    case Push:
    case Pop: {
        CellLocker locker { object };
        if (isRestrictedToThread(object))
            return { };
        auto* array = uncheckedDowncast<JSArray>(object);
        if (access.kind == Pop)
            return array->pop(globalObject);
        array->pushInline(globalObject, value());
        return jsNumber(array->length());
    }
    case Next: {
        JSValue next;
        return uncheckedDowncast<JSArrayIterator>(object)->nextOfArrayLike(globalObject, next) ? next : vm.fastArraySentinel();
    }
    }
    RELEASE_ASSERT_NOT_REACHED();
}

JSC_DEFINE_JIT_OPERATION(operationAccessSharedElements, EncodedJSValue, (JSGlobalObject* globalObject, JSObject* object, int32_t index, int64_t bits, uint32_t access))
{
    assumeThreadsEnabledIs<true>();
    VM& vm = globalObject->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);

    OPERATION_RETURN(scope, JSValue::encode(accessSharedElements(globalObject, vm, object, index, bits, std::bit_cast<SharedElementAccess>(access))));
}

void SpeculativeJIT::compileAccessSharedElements(Node* node)
{
    auto access = SharedElementAccess::of(node);
    Edge valueEdge = access.hasIndex() ? node->child3() : node->child2();
    DFG_NODE_DO_TO_CHILDREN(m_graph, node, speculate);

    SpeculateCellOperand object(this, node->child1());
    std::optional<SpeculateStrictInt32Operand> index;
    std::optional<JSValueOperand> value;
    std::optional<GPRTemporary> bitsOfDouble;
    GPRReg objectGPR = object.gpr();
    GPRReg indexGPR = access.hasIndex() ? index.emplace(this, node->child2()).gpr() : objectGPR;
    GPRReg bitsGPR = objectGPR;
    if (valueEdge && access.shape == DoubleShape) {
        SpeculateDoubleOperand number(this, valueEdge);
        bitsGPR = bitsOfDouble.emplace(this).gpr();
        moveDoubleTo64(number.fpr(), bitsGPR);
    } else if (valueEdge)
        bitsGPR = value.emplace(this, valueEdge, ManualOperandSpeculation).gpr();

    GPRTemporary result(this);
    GPRTemporary scratch1(this);
    GPRTemporary scratch2(this);
    GPRReg resultGPR = result.gpr();

    JumpList slowCases = access.emit(*this, vm(), objectGPR, indexGPR, bitsGPR, resultGPR, scratch1.gpr(), scratch2.gpr());
    addSlowPathGenerator(slowPathCall(slowCases, this, operationAccessSharedElements, resultGPR, LinkableConstant::globalObject(*this, node), objectGPR, indexGPR, bitsGPR, TrustedImm32(access.asWord())));
    speculationCheck(access.exitKind(), JSValueSource(), nullptr, branchIfEmpty(resultGPR));

    if (!node->hasResult())
        noResult(node);
    else if (access.givesDouble) {
        FPRTemporary number(this);
        doubleResult(unboxDouble(resultGPR, resultGPR, number.fpr()), node);
    } else
        jsValueResult(resultGPR, node, access.resultType() == SpecInt32Only ? DataFormatJSInt32 : DataFormatJS);
}

class SharedElementsLoweringPhase : public Phase {
    using Kind = SharedElementAccess::Kind;
    using Miss = SharedElementAccess::Miss;

public:
    SharedElementsLoweringPhase(Graph& graph)
        : Phase(graph, "shared elements lowering"_s)
    {
    }

    bool run()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->hasArrayMode() && node->arrayMode().usesButterfly())
                    lower(node);
            }
        }
        return m_changed;
    }

private:
    void lower(Node* node)
    {
        ArrayMode mode = node->arrayMode();
        auto child = [&](unsigned i) { return m_graph.child(node, i); };
        Miss miss = mode.isInBounds() ? Miss::Exits : Miss::DoesAnything;

        switch (node->op()) {
        case GetArrayLength:
            return convert(node, Kind::Length, Miss::Exits, child(0));
        case GetByVal:
            if (mode.type() == Array::Undecided)
                miss = m_graph.hasExitSite(node, NegativeIndex) ? Miss::DoesAnything : Miss::GivesUndefined;
            else if (mode.isOutOfBoundsSaneChain())
                miss = Miss::GivesUndefined;
            return convert(node, Kind::Get, miss, child(0), child(1));
        case HasIndexedProperty:
            return convert(node, Kind::Has, miss, child(0), child(1));
        case PutByVal:
            return convert(node, Kind::Put, miss, child(0), child(1), child(2));
        case PutByValDirect:
            return convert(node, Kind::PutDirect, miss, child(0), child(1), child(2));
        case ArrayPush:
            DFG_ASSERT(m_graph, node, node->numChildren() == 3);
            return convert(node, Kind::Push, Miss::DoesAnything, child(1), child(2));
        case ArrayPop:
            return convert(node, Kind::Pop, Miss::DoesAnything, child(0));
        default:
            return;
        }
    }

    void convert(Node* node, Kind kind, Miss miss, Edge object, Edge child2 = Edge(), Edge child3 = Edge())
    {
        IndexingType shape = toIndexingShape(node->arrayMode().type());
        SharedElementAccess access {
            .kind = kind,
            .miss = miss,
            .shape = shape >= Int32Shape && shape <= ContiguousShape ? shape : NoIndexingShape,
            .isStrict = node->hasECMAMode() && node->ecmaMode().isStrict(),
            .givesDouble = node->hasDoubleResult(),
        };
        // Fixup has made a GetButterfly for each access.
        if (Edge storage = node->flags() & NodeHasVarArgs ? m_graph.child(node, node->storageChildIndex()) : node->child2())
            storage->remove(m_graph);
        node->convertToAccessSharedElements(access.asWord(), object, child2, child3);
        m_changed = true;
    }

    bool m_changed { false };
};

bool performSharedElementsLowering(Graph& graph)
{
    return runPhase<SharedElementsLoweringPhase>(graph);
}

} // namespace JSC::DFG

IGNORE_WARNINGS_END

#endif // ENABLE(DFG_JIT)
