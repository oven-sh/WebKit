#pragma once

#include "DFGClobbersExitState.h"
#include "PyCode.h"

namespace JSC::DFG {

struct FixupPhase::Python {
    using F = Py::Operation;
    using I = Py::Intrinsic;
    using enum Py::Arithmetic;

    Node* inserted(Node* result) { return node->origin.exitOK &= !clobbersExitState(graph, result), result; }
    Node* insert(SpeculatedType type, NodeType op, auto... arguments) { return inserted(phase.m_insertionSet.insertNode(phase.m_indexInBlock, type, op, node->origin, arguments...)); }
    Node* insertVarargs(SpeculatedType type, NodeType op, OpInfo first, OpInfo second, std::initializer_list<Edge> children)
    {
        unsigned start = graph.m_varArgChildren.size();
        graph.m_varArgChildren.appendList(children);
        return inserted(phase.m_insertionSet.insertNode(phase.m_indexInBlock, type, Node::VarArg, op, node->origin, first, second, start, children.size()));
    }
    Node* constant(JSValue value) { return phase.m_insertionSet.insertConstant(phase.m_indexInBlock, node->origin, value); }
    Node* number(int value) { return constant(jsNumber(value)); }
    Node* none() { return constant(jsUndefined()); }
    Edge use(Node* child, UseKind kind)
    {
        phase.observeUseKindOnNode(child, isCell(kind) ? CellUse : kind);
        return Edge(child, kind);
    }
    Edge int32(Node* child) { return use(child, Int32Use); }
    Edge real(Node* child) { return use(child, DoubleRepUse); }
    Edge numeric(Node* child, Py::Arithmetic mode)
    {
        if (child->prediction() & SpecBoolean)
            child = insert((child->prediction() & ~SpecBoolean) | SpecBoolInt32, BooleanToNumber, use(child, is(child, SpecBoolean) ? BooleanUse : UntypedUse));
        return use(child, mode == Int32 ? Int32Use : mode == Int52 ? Int52RepUse : DoubleRepUse);
    }
    Node* checked(Node* child, UseKind kind)
    {
        insert(SpecNone, Check, use(child, kind));
        return child;
    }
    static bool is(Node* child, SpeculatedType type) { return child && isSubtypeSpeculation(child->prediction(), type) && child->prediction(); }
    static bool isEmpty(Node* child) { return !child || (child->isConstant() && !child->asJSValue()); }
    static bool isPowerOfTwo(Node* child) { return child->isInt32Constant() && child->asInt32() > 0 && hasOneBitSet(child->asInt32()); }
    bool hasExit(ExitKind kind) { return graph.hasExitSite(node, kind); }
    static Node* pure(Node* result)
    {
        result->clearFlags(NodeMustGenerate);
        return result;
    }
    static Node* asDouble(Node* result)
    {
        result->setResult(NodeResultDouble);
        return pure(result);
    }
    Node* intrinsic(I kind, Edge a, Edge b = Edge(), Edge c = Edge(), uint64_t payload = 0)
    {
        auto& info = Py::infoOf(kind);
        SpeculatedType type = info.result == NodeResultJS || info.result == NodeResultDouble ? node->prediction() : info.type;
        Node* result = insert(type, PyIntrinsic, OpInfo(std::bit_cast<uint64_t>(Py::NodeData { kind, payload })), OpInfo(type), a, b, c);
        result->setResult(info.result);
        return info.mayExit || (info.writes & ~Py::Identities) ? result : pure(result);
    }
    Node* attempt(F operation, Edge a, Edge b = Edge(), Edge c = Edge()) { return insert(node->prediction(), PyTry, OpInfo(std::bit_cast<uint64_t>(Py::NodeData { operation, 0 })), OpInfo(node->prediction()), a, b, c); }
    void require(Node* condition, bool expected = true, ExitKind kind = { }) { intrinsic(expected ? I::CheckTrue : I::CheckFalse, Edge(condition, KnownBooleanUse), Edge(), Edge(), kind); }
    Node* compare(NodeType op, Edge a, Edge b) { return pure(insert(SpecBoolean, op, a, b)); }
    Node* negate(Node* condition, bool shouldNegate = true) { return condition && shouldNegate ? pure(insert(SpecBoolean, LogicalNot, Edge(condition, KnownBooleanUse))) : condition; }
    Node* field(Node* base, uint64_t index, SpeculatedType type) { return insert(type, GetInternalField, OpInfo(index | Py::immutableField), OpInfo(type), Edge(base, KnownCellUse)); }
    // It takes over what has just been made.
    Node* newObject(Structure* structure, unsigned fieldCount, std::span<Node* const> values, uint64_t flags = Py::immutableField)
    {
        Node* object = insert(speculationFromStructure(structure), NewInternalFieldObject, OpInfo(graph.registerStructure(structure)), OpInfo(fieldCount));
        for (unsigned i = values.size(); i--;) {
            if (values[i])
                insert(SpecNone, PutInternalField, OpInfo(i | flags), Edge(object, KnownCellUse), Edge(isNew(values[i]) ? values[i] : retained(values[i])));
        }
        return object;
    }
    Structure* structureOf(Py::TypeSpec& spec) { return TRY(runtime.typeIfMade(spec))->structureIfMade; }
    Node* newIterator(Structure* structure, unsigned fieldCount, std::span<Node* const> values) { return newObject(structure, fieldCount, values, 0); }
    Node* newTupleToLend(int count) { return newObject(runtime.tupleStructure, count + 2, std::span<Node* const>({ number(count), none(), none(), none() }).first(count + 1), 0); }
    bool isExactly(Node* child, SpeculatedType type, std::initializer_list<Py::PyType*> candidates)
    {
        StructureSet structures;
        for (Py::PyType* candidate : candidates) {
            if (Structure* structure = candidate->structureIfMade)
                structures.add(structure);
        }
        TRY(is(child, type) && !structures.isEmpty() && !hasExit(BadCache));
        return insert(SpecNone, CheckStructure, OpInfo(graph.addStructureSet(structures)), use(child, CellUse));
    }
    bool isSet(Node* child) { return isExactly(child, SpecPySet, { types.set, types.frozenset }); }
    bool isBytes(Node* child) { return !isArray(child) && isExactly(child, SpecUint8Array, { types.bytes, types.bytearray }); }

    // Numbers

    Node* arithmetic(NodeType op, Py::Arithmetic mode, Edge a, Edge b = Edge())
    {
        Node* result = insert(mode == Int32 ? SpecInt32Only : mode == Int52 ? SpecInt52Any : node->prediction(), op, OpInfo(mode == Double ? Arith::DoOverflow : Arith::CheckOverflow), a, b);
        if (mode == Int52)
            result->setResult(NodeResultInt52);
        return mode == Double ? withIdentity(asDouble(result)) : result;
    }
    Node* withIdentity(Node* result) { return node->prediction() & SpecDoubleNaN ? intrinsic(I::FreshNaN, Edge(result, DoubleRepUse)) : result; }
    Node* bitwise(NodeType op, Edge a, Edge b = Edge()) { return pure(insert(SpecInt32Only, op, a, b)); }
    Node* narrow(Edge wide) { return pure(insert(SpecInt32Only, ValueToInt32, wide)); }
    Node* callFloatFunction(double (*function)(double, double), Edge a, Edge b) { return intrinsic(I::FloatFunction, a, b, Edge(), std::bit_cast<uintptr_t>(function)); }
    Node* round(NodeType op, Node* value)
    {
        if (is(value, SpecInt32Only))
            return checked(value, Int32Use);
        TRY(is(value, Py::SpecFloat) && is(node, SpecInt32Only | SpecAnyIntAsDouble) && !hasExit(Int52Overflow));
        bool isNarrow = is(node, SpecInt32Only) && !hasExit(Overflow);
        Node* result = insert(SpecInt32Only, op, OpInfo(static_cast<uint32_t>(isNarrow ? Arith::RoundingMode::Int32 : Arith::RoundingMode::Double)), OpInfo(SpecInt32Only), real(value));
        result->setResult(NodeResultInt32);
        return isNarrow ? result : insert(SpecInt52Any, Int52Rep, Edge(asDouble(result), DoubleRepRealUse));
    }
    Node* compute(F operation, Py::Arithmetic mode, Node* left, Node* right)
    {
        bool isShift = operation == F::leftShift || operation == F::rightShift, isNarrowing = mode == Int52 && is(node, SpecInt32Only);
        Edge a = numeric(left, mode), b = isEmpty(right) ? Edge() : numeric(right, isShift ? Int32 : mode);
        auto sized = [&](I kind) { return static_cast<I>(static_cast<int>(kind) + (mode == Int52) * 4); };
        auto shiftRight = [&](int count) { return mode == Int32 ? bitwise(ArithBitRShift, a, int32(number(count))) : intrinsic(I::WideRightShift, a, int32(number(count))); };
        auto combine = [&](NodeType op, I wide) {
            Node* result = mode == Int32 ? bitwise(op, a, b) : isNarrowing ? bitwise(op, int32(narrow(a)), int32(narrow(b))) : intrinsic(wide, a, b);
            return is(left, SpecBoolean) && is(right, SpecBoolean) ? pure(insert(SpecBoolean, ToBoolean, int32(result))) : result;
        };
        switch (operation) {
        case F::add: return arithmetic(ArithAdd, mode, a, b);
        case F::subtract: return arithmetic(ArithSub, mode, a, b);
        case F::multiply: return arithmetic(ArithMul, mode, a, b);
        case F::negative: return arithmetic(ArithNegate, mode, a);
        case F::invert: return mode == Int32 ? bitwise(ArithBitNot, a) : intrinsic(I::WideBitXor, a, numeric(number(-1), mode));
        case F::bitAnd: return combine(ArithBitAnd, I::WideBitAnd);
        case F::bitOr: return combine(ArithBitOr, I::WideBitOr);
        case F::bitXor: return combine(ArithBitXor, I::WideBitXor);
        case F::trueDivide:
            require(compare(CompareEq, b, real(number(0))), false);
            return arithmetic(ArithDiv, mode, a, b);
        case F::power: return mode == Double ? callFloatFunction(Py::floatPower, a, b) : arithmetic(ArithMul, mode, a, a);
        case F::floorDivide: return mode == Double ? callFloatFunction(Py::floatFloorDivide, a, b) : isPowerOfTwo(right) ? shiftRight(ctz(right->asInt32())) : intrinsic(sized(I::FloorDivide), a, b);
        case F::remainder:
            if (mode != Double && isPowerOfTwo(right))
                return bitwise(ArithBitAnd, mode == Int32 ? a : int32(narrow(a)), int32(number(right->asInt32() - 1)));
            if (isNarrowing)
                return narrow(Edge(intrinsic(I::WideRemainder, a, numeric(checked(right, Int32Use), mode)), Int52RepUse));
            return mode == Double ? callFloatFunction(Py::floatMod, a, b) : intrinsic(sized(I::Remainder), a, b);
        case F::rightShift: return right->isInt32Constant() && right->asUInt32() < 32 ? shiftRight(right->asInt32()) : intrinsic(sized(I::RightShift), a, b);
        case F::leftShift: return intrinsic(sized(I::LeftShift), a, b);
        case F::compareLT: return compare(CompareLess, a, b);
        case F::compareLE: return compare(CompareLessEq, a, b);
        case F::compareGT: return compare(CompareGreater, a, b);
        case F::compareGE: return compare(CompareGreaterEq, a, b);
        case F::compareEQ: case F::compareNE: return negate(compare(CompareEq, a, b), operation == F::compareNE);
        default: return nullptr;
        }
    }

    Node* errorOfSum(Node* total, Node* item, Node* error)
    {
        TRY(is(total, Py::SpecFloat) && is(item, SpecFullNumber) && is(node, SpecNonIntAsDouble));
        auto add = [&](Node* a, Node* b, NodeType op = ArithAdd) { return arithmetic(op, Double, real(a), real(b)); };
        Node *sum = add(total, item), *added = add(sum, total, ArithSub), *result = add(error, add(add(total, add(sum, added, ArithSub), ArithSub), add(item, added, ArithSub)));
        return require(compare(CompareEq, real(result), real(result))), result;
    }

    // Sequences

    void checkInheritance(Node* base, RegisteredStructureSet structures)
    {
        JSType type = Py::PyType::of(structures[0].get())->layout.derivedJSType;
        if (Structure* exact = type == DerivedArrayType ? runtime.listStructure : type == PyDerivedTupleType ? runtime.tupleStructure : runtime.dictStructure; !typeCode && (base->prediction() & speculationFromStructure(exact)))
            structures.add(graph.registerStructure(exact));
        TRY_VOID(is(base, structures.speculationFromStructures()));
        insert(SpecNone, CheckStructure, OpInfo(graph.addStructureSet(structures)), use(base, CellUse));
        heir = { base, type };
    }
    ArrayMode modeOf(Node* sequence, Array::Action action = Array::Read) { return ArrayMode(Array::Contiguous, is(sequence, SpecArray) ? Array::OriginalNonCopyOnWriteArray : isTuple(sequence) ? Array::NonArray : Array::Array, Array::InBounds, Array::AsIs, action); }
    bool isList(Node* child) { return (is(child, SpecArray) || heir == std::pair { child, DerivedArrayType }) && !hasExit(BadCache) && !hasExit(LoadFromHole) && !hasExit(BadIndexingType); }
    bool isTuple(Node* child) { return is(child, SpecPyTuple) || heir == std::pair { child, PyDerivedTupleType }; }
    bool isDict(Node* child) { return is(child, SpecPyDict) || heir == std::pair { child, PyDerivedDictType }; }
    bool isArray(Node* child) { return heir.first == child && typeCode; }
    Edge unlessHeir(Node* child, UseKind kind) { return use(child, child == heir.first ? KnownCellUse : kind); }
    Node* sizeOfTuple(Node* tuple) { return insert(SpecNone, Check, unlessHeir(tuple, PyTupleUse)), field(tuple, Py::lengthOfTuple, SpecInt32Only); }
    Node* storageOf(Node* sequence)
    {
        if (isTuple(sequence))
            return intrinsic(I::TupleStorage, unlessHeir(sequence, PyTupleUse));
        use(sequence, CellUse);
        return phase.checkArray(modeOf(sequence, Array::Write), node->origin, sequence, nullptr);
    }
    Node* narrowString(Node* string)
    {
        Node* resolved = insert(string->prediction(), ResolveRope, Edge(checked(string, StringUse), KnownStringUse));
        intrinsic(I::CheckNoSurrogates, Edge(resolved, KnownStringUse));
        return resolved;
    }
    Node* lengthOfString(Node* string) { return insert(SpecInt32Only, GetArrayLength, OpInfo(ArrayMode(Array::String, Array::Read).asWord()), Edge(string, KnownCellUse)); }
    Node* lengthOf(Node* value)
    {
        if (isList(value) || (isTuple(value) && value->op() != NewInternalFieldObject))
            return insert(SpecInt32Only, GetArrayLength, OpInfo(modeOf(value).asWord()), Edge(value, KnownCellUse), Edge(storageOf(value), KnownStorageUse));
        if (isTuple(value))
            return field(value, Py::lengthOfTuple, SpecInt32Only);
        if (is(value, SpecString)) {
            intrinsic(I::CheckNoSurrogates, use(value, StringUse));
            return lengthOfString(value);
        }
        if (isDict(value))
            return intrinsic(I::LoadSize, unlessHeir(value, PyDictUse), Edge(), Edge(), OBJECT_OFFSETOF(Py::PyDict, used));
        ptrdiff_t offset = TRY(isArray(value) ? OBJECT_OFFSETOF(Py::PyArrayFields, size) : isSet(value) ? OBJECT_OFFSETOF(Py::PySet, used) : isBytes(value) ? OBJECT_OFFSETOF(Py::PyByteView, byteCount) : 0);
        return intrinsic(I::LoadSize, Edge(value, KnownCellUse), Edge(), Edge(), offset);
    }
    Edge indexInto(Node* sequence, Node* index)
    {
        if (index->isInt32Constant())
            return int32(index->asInt32() < 0 ? arithmetic(ArithAdd, Int32, int32(lengthOf(sequence)), int32(index)) : index);
        return int32(hasExit(OutOfBounds) ? intrinsic(I::WrapIndex, int32(index), int32(lengthOf(sequence))) : index);
    }
    Node* itemOf(Node* sequence, Edge index, SpeculatedType type) { return insertVarargs(type, GetByVal, OpInfo(modeOf(sequence).asWord()), OpInfo(type), { Edge(sequence, KnownCellUse), index, Edge(storageOf(sequence), KnownStorageUse) }); }
    Edge asKey(Node* key) { return use(key, is(key, SpecInt32Only) ? Int32Use : is(key, SpecString) ? StringUse : is(key, SpecPyTuple) ? PyTupleUse : UntypedUse); }
    Node* getItem(Node* base, Node* key)
    {
        if (isDict(base))
            return attempt(F::dictGetItem, unlessHeir(base, PyDictUse), asKey(key));
        TRY(is(key, SpecInt32Only | SpecInt52Any));
        if (isTuple(base) && key->isInt32Constant() && key->asUInt32() < 64) {
            require(compare(CompareLess, int32(key), int32(sizeOfTuple(base))));
            return field(base, key->asInt32() + 1, node->prediction());
        }
        if (isList(base) || isTuple(base))
            return itemOf(base, indexInto(base, key), node->prediction());
        if (isArray(base) && strchr(is(node, SpecInt32Only) ? "bBhHiIlLqQ" : is(node, Py::SpecFloat) ? "fd" : "IlLqQ", typeCode))
            return intrinsic(is(node, SpecInt32Only) ? I::LoadInt : is(node, Py::SpecFloat) ? I::LoadFloat : I::LoadWideInt, Edge(base, KnownCellUse), indexInto(base, key), Edge(), typeCode);
        if (is(base, SpecString))
            return insert(SpecString, StringAt, OpInfo(ArrayMode(Array::String, Array::Read, Array::InBounds).asWord()), Edge(narrowString(base), KnownStringUse), int32(key));
        return isBytes(base) ? intrinsic(I::LoadByte, Edge(base, KnownCellUse), indexInto(base, key)) : nullptr;
    }
    Node* isLentUnlessNever(Node* list)
    {
        Node* result = intrinsic(I::IsSpecial, Edge(list, KnownCellUse), Edge(), Edge(), Py::Life::isLent);
        return hasExit(BadTypeInfoFlags) ? result : (require(result, false, BadTypeInfoFlags), nullptr);
    }
    Node* onlyIf(Node* condition, bool expected, Node* value)
    {
        Node* result = intrinsic(I::OrNone, Edge(value), Edge(condition, KnownBooleanUse), Edge(), expected);
        return result->predict(SpecHeapTop), result;
    }
    Node* willStore(Node* isLent, Node* value) { return isLent ? intrinsic(I::Lend, Edge(onlyIf(isLent, true, value))), onlyIf(isLent, false, value) : value; } // What to retain.
    Node* replacedBy(Node* value, Node* old) { return node->origin.exitOK = false, retained(value), owned = old; }
    Node* mapAdd(Node* base, Node* key, Node* value) { return isDict(base) ? replacedBy(value, attempt(F::dictReplace, unlessHeir(base, PyDictUse), asKey(key), Edge(value))) : nullptr; }
    Node* setItem(Node* base, Node* key, Node* value)
    {
        bool isIndex = is(key, SpecInt32Only | SpecInt52Any);
        if (isIndex && isList(base)) {
            Edge index = indexInto(base, key);
            Node* old = itemOf(base, index, SpecHeapTop);
            Node* isLent = isLentUnlessNever(base);
            Node* kept = expect(value) ? value : willStore(isLent, value);
            insertVarargs(SpecNone, PutByVal, OpInfo(modeOf(base, Array::Write).asWord()), OpInfo(ECMAMode::strict()), { Edge(base, KnownCellUse), index, Edge(value), Edge(storageOf(base), KnownStorageUse), Edge() });
            return replacedBy(kept, isLent ? onlyIf(isLent, false, old) : old);
        }
        if (isIndex && is(value, SpecInt32Only) && !isArray(base) && isExactly(base, SpecUint8Array, { types.bytearray }))
            return intrinsic(I::StoreByte, Edge(base, KnownCellUse), indexInto(base, key), int32(value));
        if (bool isFloat = typeCode == 'd'; isIndex && isArray(base) && (isFloat ? is(value, SpecFullNumber) : is(value, SpecInt32Only | SpecAnyIntAsDouble | SpecInt52Any) && strchr("bBhHiIlLqQ", typeCode)))
            return intrinsic(I::StoreNumber, Edge(base, KnownCellUse), indexInto(base, key), numeric(value, isFloat ? Double : Int52), typeCode);
        return mapAdd(base, key, value) ?: hasExit(PyDrop) ? nullptr : attempt(F::setNativeItem, Edge(base), Edge(key), Edge(value));
    }
    Node* append(Node* list, Node* item)
    {
        Node* storage = storageOf(TRY(isList(list) ? list : nullptr));
        Node* kept = expect(item) ? item : willStore(isLentUnlessNever(list), item);
        return replacedBy(kept, intrinsic(I::ListAppend, Edge(list, KnownCellUse), Edge(item), Edge(storage, KnownStorageUse)));
    }
    Node* pop(Node* list)
    {
        Node* storage = storageOf(list);
        Node* isLent = isLentUnlessNever(list);
        Node* result = intrinsic(I::ListPop, Edge(list, KnownCellUse), Edge(storage, KnownStorageUse));
        return isLent ? node->origin.exitOK = false, replacedBy(onlyIf(isLent, true, result), result) : owned = result;
    }
    Node* extend(Node* list, Node* items, Node* result)
    {
        TRY(isList(list) && (isList(items) || is(items, SpecPyTuple)));
        storageOf(list);
        storageOf(items);
        return attempt(F::listExtend, Edge(list), Edge(items), Edge(result));
    }
    Node* unpack(Node* value, Node* count)
    {
        if (isTuple(value)) {
            require(compare(CompareEq, int32(sizeOfTuple(value)), int32(count)));
            return value;
        }
        TRY(isList(value) && count->asUInt32() - 1 < 16);
        require(compare(CompareEq, int32(lengthOf(value)), int32(count)));
        return newObject(runtime.tupleStructure, count->asInt32() + 2, Vector<Node*, 8>(count->asInt32() + 1, [&](size_t i) { return i ? itemOf(value, int32(number(i - 1)), SpecHeapTop) : count; }));
    }
    Node* concatenate(Node* left, Node* right)
    {
        auto isNarrowConstant = [](Node* child) { return child->isConstant() && asString(child->asJSValue())->is8Bit(); };
        TRY(is(left, SpecString) && is(right, SpecString));
        if (!isNarrowConstant(left) && !isNarrowConstant(right))
            intrinsic(I::CheckNoSurrogates, use(right, StringUse));
        return insert(SpecString, MakeRope, Edge(checked(left, StringUse), KnownStringUse), Edge(checked(right, StringUse), KnownStringUse));
    }
    Node* newRange(Node* start, Node* stop, Node* step)
    {
        TRY(graph.m_plan.isFTL() && is(start, SpecInt32Only) && is(stop, SpecInt32Only) && is(step, SpecInt32Only) && !hasExit(Overflow) && types.range->structureIfMade);
        Node* length = intrinsic(I::RangeLength, int32(start), int32(stop), int32(step));
        return newObject(types.range->structureIfMade, 5, std::array { start, stop, step, length, arithmetic(ArithAdd, Int32, int32(start), int32(arithmetic(ArithMul, Int32, int32(length), int32(step)))) });
    }
    // Where a loop starts, if it needs no iterator.
    Node* firstIndexOf(Node* value)
    {
        if (isList(value) || is(value, SpecPyTuple))
            return storageOf(value), number(0);
        if (is(value, SpecString))
            return checked(value, StringUse), number(0);
        if (isExactly(value, SpecPyGenerator, { types.generator }))
            return field(value, PY_FIELD(PyGenerator, resumeFunction), SpecPyCallable);
        TRY(is(value, SpecPyRange));
        require(insert(SpecBoolean, IsNumber, Edge(field(checked(value, PyRangeUse), PY_FIELD(PyRange, end), SpecInt32Only))));
        return field(value, PY_FIELD(PyRange, start), SpecInt32Only);
    }

    bool isPlainSequence(Node* value) { return !is(value, SpecPyGenerator) && firstIndexOf(value); }
    Node* newZip(Node* a, Node* b, Node* c)
    {
        int count = 2 + !isEmpty(c);
        TRY(structureOf(Py::zip_spec) && isPlainSequence(a) && isPlainSequence(b) && (isEmpty(c) || isPlainSequence(c)));
        return newIterator(structureOf(Py::zip_spec), 6, std::array<Node*, 4> { number(0), newObject(runtime.tupleStructure, count + 2, std::span<Node* const>({ number(count), a, b, c }).first(count + 1)), nullptr, newTupleToLend(count) });
    }
    Node* newReversed(Node* value)
    {
        if (isList(value))
            return newIterator(TRY(structureOf(Py::list_reverseiterator_spec)), 2, std::array { value, arithmetic(ArithSub, Int32, int32(lengthOf(value)), int32(number(1))) });
        TRY(is(value, SpecPyRange) && !hasExit(Overflow) && firstIndexOf(value));
        Edge step = int32(field(value, PY_FIELD(PyRange, step), SpecInt32Only));
        insert(SpecNone, Check, Edge(field(value, PY_FIELD(PyRange, stop), SpecBytecodeNumber), NumberUse));
        return newIterator(TRY(structureOf(Py::range_iterator_spec)), 5, std::array { arithmetic(ArithSub, Int32, int32(field(value, PY_FIELD(PyRange, end), SpecInt32Only)), step), none(), arithmetic(ArithNegate, Int32, step), field(value, PY_FIELD(PyRange, length), SpecInt32Only) });
    }
    static bool isNewIterator(Node* value) { return value->op() == Identity && value->child1()->op() == NewInternalFieldObject && Py::PyType::of(value->child1()->structure().get())->tp_iter == Py::selfIter; }

    // Tests

    Node* isTrue(Node* value)
    {
        if (is(value, SpecBoolean))
            return checked(value, BooleanUse);
        if (is(value, SpecInt32Only) || is(value, SpecString) || is(value, SpecString | SpecOther))
            return pure(insert(SpecBoolean, ToBoolean, use(value, is(value, SpecInt32Only) ? Int32Use : is(value, SpecString) ? StringUse : StringOrOtherUse)));
        if (is(value, SpecFullNumber))
            return negate(compare(CompareEq, real(value), real(number(0))));
        Node* length = lengthOf(value);
        return length ? pure(insert(SpecBoolean, ToBoolean, int32(length))) : intrinsic(I::IsTrue, Edge(value));
    }
    Node* isSame(Node* a, Node* b)
    {
        for (auto [known, other] : { std::pair { b, a }, { a, b } }) {
            if (known->isUndefinedOrNullConstant())
                return insert(SpecBoolean, IsUndefinedOrNull, Edge(other));
            if (is(known, SpecObject) || is(known, SpecBoolean) || is(known, SpecString))
                return intrinsic(I::HasSameBits, use(known, is(known, SpecObject) ? ObjectUse : is(known, SpecString) ? StringUse : BooleanUse), Edge(other));
        }
        return intrinsic(I::IsSame, Edge(a), Edge(b));
    }
    Node* isEqual(Node* a, Node* b)
    {
        if (is(a, SpecString) && is(b, SpecString)) {
            UseKind kind = is(a, SpecStringIdent) && is(b, SpecStringIdent) ? StringIdentUse : StringUse;
            return compare(CompareStrictEq, use(a, kind), use(b, kind));
        }
        return is(a, SpecString | SpecOther) && is(b, SpecString) ? compare(CompareStrictEq, Edge(checked(a, StringOrOtherUse)), use(b, StringUse)) : nullptr;
    }
    Node* contains(Node* container, Node* item)
    {
        return isDict(container) ? attempt(F::dictContains, unlessHeir(container, PyDictUse), asKey(item)) : isSet(container) ? attempt(F::setContains, Edge(container, KnownCellUse), asKey(item)) : nullptr;
    }
    // So that questions about the type can be answered now.
    Edge withExpectedType(Node* value)
    {
        for (auto [type, kind] : { std::pair { SpecInt32Only, Int32Use }, { SpecString, StringUse }, { SpecBoolean, BooleanUse }, { SpecOther, OtherUse }, { SpecPyTuple, PyTupleUse }, { SpecPyDict, PyDictUse }, { Py::SpecFloat, PyFloatUse } }) {
            if (is(value, type))
                return use(value, kind);
        }
        if (isList(value))
            storageOf(value);
        return Edge(value);
    }

    Node* callNative(const Py::MethodDef& def, Node* self, Node* a, Node* b, unsigned count)
    {
        bool takesNumber = count == 1 && is(a, SpecFullNumber);
        if (is(self, SpecArray | SpecDerivedArray))
            heir = { self, DerivedArrayType };
        switch (def.id) {
#define CASE(name) case Py::nativeID(name):
        CASE("builtins.len") return lengthOf(a);
        CASE("builtins.isinstance") return count == 2 ? attempt(F::isInstance, withExpectedType(a), Edge(b)) : nullptr;
        CASE("builtins.abs") return is(a, Py::SpecFloat) ? arithmetic(ArithAbs, Double, real(a)) : is(a, SpecInt32Only) && !hasExit(Overflow) ? arithmetic(ArithAbs, Int32, int32(a)) : nullptr;
        CASE("builtins.min") CASE("builtins.max") {
            bool isMin = def.name[1] == 'i';
            TRY(count == 2);
            if (is(a, Py::SpecFloat) && is(b, Py::SpecFloat))
                return intrinsic(isMin ? I::FloatMin : I::FloatMax, real(a), real(b));
            TRY(is(a, SpecInt32Only) && is(b, SpecInt32Only));
            Node* result = insertVarargs(SpecInt32Only, isMin ? ArithMin : ArithMax, { }, { }, { int32(a), int32(b) });
            result->setResult(NodeResultInt32);
            return result;
        }
        CASE("builtins.ord") {
            TRY(is(a, SpecString));
            require(compare(CompareEq, int32(lengthOfString(checked(a, StringUse))), int32(number(1))));
            return insert(SpecInt32Only, StringCharCodeAt, OpInfo(ArrayMode(Array::String, Array::Read).asWord()), Edge(insert(SpecString, ResolveRope, Edge(a, KnownStringUse)), KnownStringUse), int32(number(0)));
        }
        CASE("builtins.chr") {
            TRY(is(a, SpecInt32Only));
            require(compare(CompareBelow, int32(a), int32(number(0x10000))));
            return pure(insert(SpecString, StringFromCharCode, int32(a)));
        }
        CASE("list.append") return append(self, a);
        CASE("list.extend") return extend(self, a, none());
        CASE("list.pop") return !count && isList(self) ? pop(self) : nullptr;
        CASE("dict.get")
            if (TRY(count && is(self, SpecPyDict | SpecObjectOther)); !is(self, SpecPyDict))
                require(pure(insert(SpecBoolean, IsCellWithType, OpInfo(JSTypeRange { PyDictType, PyDerivedDictType }), Edge(self))));
            return attempt(F::dictGet, use(self, is(self, SpecPyDict) ? PyDictUse : KnownCellUse), asKey(a), Edge(b ?: none()));
        CASE("math.floor") return round(ArithFloor, a);
        CASE("math.ceil") return round(ArithCeil, a);
        CASE("math.trunc") return round(ArithTrunc, a);
        CASE("math.fabs") return takesNumber ? arithmetic(ArithAbs, Double, real(a)) : nullptr;
        CASE("math.sqrt")
            TRY(takesNumber);
            require(compare(CompareGreaterEq, real(a), real(number(0))));
            return asDouble(insert(node->prediction(), ArithSqrt, real(a)));
#define UNARY(name) CASE("math." #name) return takesNumber ? callFloatFunction([](double x, double) { return name(x); }, real(a), real(a)) : nullptr;
#define BINARY(name) CASE("math." #name) return is(a, SpecFullNumber) && is(b, SpecFullNumber) ? callFloatFunction([](double x, double y) { return name(x, y); }, real(a), real(b)) : nullptr;
        UNARY(sin) UNARY(cos) UNARY(tan) UNARY(asin) UNARY(acos) UNARY(atan) UNARY(sinh) UNARY(cosh) UNARY(tanh) UNARY(exp) UNARY(log) UNARY(log2) UNARY(log10) BINARY(atan2) BINARY(pow) BINARY(fmod)
#undef BINARY
#undef UNARY
#undef CASE
        default:
            return nullptr;
        }
    }

    Node* specialize(F operation, Node* a, Node* b, Node* c)
    {
        F plain = operation >= F::testLT && operation <= F::testGE ? static_cast<F>(static_cast<int>(operation) - 6)
            : operation >= F::inPlaceAdd && operation <= F::inPlaceBitXor ? static_cast<F>(static_cast<int>(operation) - static_cast<int>(F::inPlaceAdd)) : operation;
        if (auto mode = Py::arithmeticFor(graph, node); mode != Generic)
            return compute(plain, mode, a, b);
        switch (plain) {
        case F::add: return operation != plain && extend(a, b, a) ? a : concatenate(a, b);
        case F::compareEQ: case F::compareNE: return negate(isEqual(a, b), plain == F::compareNE);
        case F::contains: case F::doesNotContain: return negate(contains(a, b), plain == F::doesNotContain);
        case F::getItem: return getItem(a, b);
        case F::setItem: return setItem(a, b, c);
        case F::mapAdd: return mapAdd(a, b, c);
        case F::listAppend: return append(a, b);
        case F::listExtend: return extend(a, b, none());
        case F::length: return lengthOf(a);
        case F::unpack: return unpack(a, b);
        case F::toBool: return isTrue(a);
        case F::newRange: return newRange(a, b, c);
        case F::newEnumerate: return is(b, SpecInt32Only) && isPlainSequence(a) ? newIterator(TRY(structureOf(Py::enumerate_spec)), 4, std::array { number(0), a, checked(b, Int32Use), newTupleToLend(2) }) : nullptr;
        case F::newZip: return newZip(a, b, c);
        case F::newReversed: return newReversed(a);
        case F::newDerivedTuple: return b->op() != NewInternalFieldObject || !is(b, SpecPyTuple) ? nullptr
            : newObject(Py::as<Py::PyType>(a->asCell())->structureIfMade, b->pyFieldCount(), Vector<Node*, 8>(b->pyFieldCount() - 1, [&](size_t i) { return field(b, i, SpecHeapTop); }));
        case F::getDelegate: return isExactly(a, SpecPyGenerator, { types.generator }) ? a : nullptr;
        case F::delegateIterator: return isExactly(a, SpecPyGenerator, { types.generator, types.coroutine }) ? none() : nullptr;
        case F::getAwaitable:
            TRY(isExactly(a, SpecPyGenerator, { types.coroutine }));
            require(compare(CompareLessEq, int32(insert(SpecInt32Only, GetInternalField, OpInfo(PY_FIELD(PyGenerator, state)), OpInfo(SpecInt32Only), Edge(a, KnownCellUse))), int32(number(0))));
            return a;
        case F::getIter:
            if (a == heir.first)
                return is(a, SpecDerivedArray | SpecObjectOther) ? newIterator(TRY(structureOf(isTuple(a) ? Py::tuple_iterator_spec : Py::list_iterator_spec)), 2, std::array { a, number(0) }) : nullptr;
            return isNewIterator(a) || firstIndexOf(a) ? a : nullptr;
        case F::firstIndex:
            if (!is(a, SpecObjectOther))
                return firstIndexOf(a);
            require(insert(SpecBoolean, IsCellWithType, OpInfo(JSTypeRange { PyObjectType, PyObjectType }), Edge(a)));
            return none();
        case F::addsAsInts:
            if (is(b, Py::SpecFloat))
                return insert(SpecNone, Check, real(b)), constant(jsBoolean(false));
            TRY(is(a, SpecInt32Only | SpecAnyIntAsDouble | SpecInt52Any) && is(b, SpecInt32Only | SpecAnyIntAsDouble | SpecInt52Any | SpecBoolean));
            return insert(SpecNone, Check, numeric(a, is(a, SpecInt32Only) ? Int32 : Int52), numeric(b, is(b, SpecInt32Only | SpecBoolean) ? Int32 : Int52)), constant(jsBoolean(true));
        case F::errorOfSum: return errorOfSum(a, b, c);
        case F::toInt: return round(ArithTrunc, a);
        case F::toFloat: return is(a, SpecFullNumber) ? asDouble(insert(node->prediction(), Identity, real(a))) : nullptr;
        case F::strObject: case F::formatObject: return is(a, SpecString) && isEmpty(b) ? checked(a, StringUse) : nullptr;
        default: return nullptr;
        }
    }

    // Lifetimes

    bool isNew(Node* value) { return value == owned || (value->origin.semantic == node->origin.semantic && (value->op() == NewInternalFieldObject || (value->op() == PyTry && !Py::borrowsResult(value)))); }
    // Whether the value turns out not to count.
    bool expect(Node* value, SpeculatedType prediction)
    {
        if (value->isConstant() || !value->hasJSResult())
            return !value->isCellConstant() || !Py::isCounting(value->asCell());
        TRY(prediction && node->origin.exitOK && !hasExit(BadType));
        for (auto [type, kind] : { std::pair { SpecInt32Only, Int32Use }, { SpecBoolean, BooleanUse }, { SpecOther, OtherUse }, { SpecFullNumber, NumberUse }, { SpecFullNumber | SpecMisc, NotCellUse }, { SpecString, StringUse }, { SpecPyRange, PyRangeUse } }) {
            if (isSubtypeSpeculation(prediction, type) && (!isCell(kind) || (!hasExit(TDZFailure) && insert(SpecNone, CheckNotEmpty, Edge(value)))))
                return insert(SpecNone, Check, Edge(value, kind));
        }
        return isSubtypeSpeculation(prediction, Py::SpecAtom | SpecInt52Any) && intrinsic(I::CheckAtom, Edge(value));
    }
    bool expect(Node* value) { return expect(value, value->prediction()); }
    Node* retained(Node* value) { return expect(value) || intrinsic(I::Retain, Edge(value)), value; }

    void fixupOperation()
    {
        F operation = node->pyData().operation();
        bool isVarargs = node->op() == PyOperationVarargs;
        auto child = [&](unsigned index) { return index < (isVarargs ? node->numChildren() : 3) ? graph.child(node, index).node() : nullptr; };
        auto* def = operation == F::callNative ? node->pyData().pointer<Py::MethodDef>() : nullptr;
        uint64_t inheritance = isVarargs || Py::indexOfPayload(node) < 3 ? 0 : node->pyData().payload;
        if (inheritance)
            node->setOpInfo(OpInfo(std::bit_cast<uint64_t>(Py::NodeData { operation, 0 })));
        if (!node->prediction() && node->origin.exitOK && !hasExit(InadequateCoverage) && !hasExit(PyFailure))
            return void(insert(SpecNone, ForceOSRExit));
        TRY_VOID(node->origin.exitOK);
        Node* result = operation == F::is || operation == F::isNot ? negate(isSame(child(0), child(1)), operation == F::isNot) : operation == F::shownTypeOf ? intrinsic(I::TypeOf, withExpectedType(child(0))) : nullptr;
        TRY_VOID(result || !hasExit(PyFailure));
        if (typeCode = inheritance >> 48; inheritance)
            checkInheritance(child(0), *std::bit_cast<RegisteredStructureSet*>(inheritance << 16 >> 16));
        if (!result && (!isVarargs || (def && isEmpty(child(1)) && node->numChildren() <= 4)))
            result = def ? callNative(*def, child(0), child(2), child(3), node->numChildren() - 2) : specialize(operation, child(0), child(1), child(2));
        if (!result) {
            if (Py::attemptOf(operation) && operation != F::listExtend && (!def || def->writes != Py::Everything) && !hasExit(PyDrop))
                node->setOp(isVarargs ? PyTryVarargs : PyTry);
            return;
        }
        result = !result->hasResult() ? none() : isNew(result) || operation == F::firstIndex ? result : retained(result);
        node->origin.exitOK = false;
        node->setResult(canonicalResultRepresentation(result->result()));
        node->convertToIdentityOn(result);
    }

    FixupPhase& phase;
    Node* node;
    Graph& graph { phase.m_graph };
    Py::Runtime& runtime { *graph.m_vm.pythonRuntime };
    Py::CoreTypes& types { runtime.types };
    Node* owned { nullptr };
    std::pair<Node*, JSType> heir { }; // Its class leaves the operation to the base.
    char typeCode { 0 };
};

bool FixupPhase::fixupPython(Node* node)
{
    switch (node->op()) {
    case PyOperation:
    case PyOperationVarargs:
        if (m_graph.isPython())
            Python { *this, node }.fixupOperation();
        return true;
    case Branch:
        return node->child1().useKind() == KnownBooleanUse;
    case PutInternalField:
        fixEdge<KnownCellUse>(node->child1());
        return node->isImmutableInternalField();
    case CompareBelow:
    case CompareLess:
    case CompareGreater:
    case CompareEq:
        fixEdge<Int32Use>(node->child1());
        fixEdge<Int32Use>(node->child2());
        node->clearFlags(NodeMustGenerate);
        return true;
    case SetLocal:
        if (Node* value = node->child1().node(); value->op() == ExtractOSREntryLocal || value->op() == ExtractCatchLocal)
            Python { *this, node }.expect(value, node->variableAccessData()->argumentAwarePrediction() | SpecEmpty);
        return false;
    case PyIntrinsic:
        if (node->isPyIntrinsic(Py::Intrinsic::Expect))
            return Python { *this, node }.expect(node->child1().node()), node->remove(m_graph), true;
        if (node->isPyIntrinsic(Py::Intrinsic::IsCounting) && Python::is(node->child1().node(), Py::SpecCounting & ~SpecTypedArrayView))
            return m_graph.convertToConstant(node, jsBoolean(true)), true;
        [[fallthrough]];
    case PyTry:
    case PyTryVarargs:
    case ArithAdd:
    case ArithMul:
    case GetByVal:
    case GetArrayLength:
        m_graph.doToChildren(node, [&](Edge edge) { Python { *this, node }.use(edge.node(), edge.useKind()); });
        return true;
    default:
        return false;
    }
}

UseKind FixupPhase::useKindToUnboxPythonNumber(Node* user, Node* value)
{
    SpeculatedType type = value->prediction();
    if (user->op() != SetLocal && !Python::is(value, Py::SpecFloat))
        return isInt32Speculation(type) ? Int32Use : NumberUse;
    return type & SpecEmpty || value->op() == ExtractOSREntryLocal || value->op() == ExtractCatchLocal ? user->operand().isTmp() ? PyFloatUse : PyFloatOrEmptyUse : type & SpecDoubleNaN ? PyFloatUse : PyRealFloatUse;
}

} // namespace JSC::DFG
