#include "config.h"
#include "PyCode.h"

#include "FrameTracers.h"

namespace JSC::Py {

static bool internConstants(PyTuple* constants)
{
    TRY(checkStack(" while interning constants"));
    for (ssize i = 0; i < constants->size(); ++i) {
        JSValue value = constants->at(i);
        if (isExactTuple(value))
            TRY(internConstants(asTuple(value)));
        else if (PyTuple* items = isExactFrozenSet(value) ? toTuple(value) : nullptr)
            constants->set(i, TRY(internConstants(items)) && std::ranges::equal(*items, *toTuple(value)) ? value : TRY(newFrozenSet(items)));
        else if (value.isString() && !isInterned(asStr(value)) && view(asStr(value)).containsOnly<[](char16_t c) { return isASCIIAlphanumeric(c) || c == '_'; }>())
            constants->set(i, intern(asStr(value)));
    }
    return true;
}

static bool internNames(PyTuple* names)
{
    for (JSValue& name : std::span(names->data(), names->size()))
        name = TRY(isExactStr(name) ? intern(asStr(name)) : systemError("non-string found in code slot"));
    return vm().writeBarrier(names), true;
}

static PyBytes* normalized(PyBytes* code, int flags)
{
    PyBytes* result = code;
    auto set = [&](ssize i, uint8_t byte) {
        if (result->data()[i] != byte)
            (result = result == code ? newBytes(code->span()) : result)->data()[i] = byte;
    };
    for (ssize i = 0, size = code->size(); i < size;) {
        if (uint8_t* unit = code->data() + i, count = opcodeTables.caches[*unit]; opcodeTables.base[*unit] == *unit && *unit != static_cast<uint8_t>(Op::GET_ITER) && (!count || (count == 1 && i + 4 <= size && !(unit[2] | unit[3])))) {
            i += 2 + 2 * count;
            continue;
        }
        set(i, opcodeTables.base[code->data()[i]]);
        if (result->data()[i] == static_cast<uint8_t>(Op::GET_ITER) && code->data()[i + 1])
            set(i + 1, flags & (CO_COROUTINE | CO_ITERABLE_COROUTINE) ? 2 : 3);
        ssize next = std::min<ssize>(i + 2 + 2 * opcodeTables.caches[result->data()[i]], code->size());
        for (i += 2; i < next; i += 2) {
            if (WTF::unalignedLoad<uint16_t>(code->data() + i))
                set(i, 0), set(i + 1, 0);
        }
    }
    return result;
}

static PyBytes* withoutColumns(PyCode* code)
{
    BytesBuilder result;
    int line = code->firstLine;
    for (PyCode::Ranges ranges(code); ranges.next(); line = ranges.computedLine) {
        bool hasLine = (ranges.firstByte >> 3 & 15) != LOCATION_NONE;
        result.append(hasLine ? 128 | LOCATION_NO_COLUMNS << 3 | (ranges.firstByte & 7) : ranges.firstByte);
        unsigned delta = std::abs(ranges.computedLine - line) << 1 | (ranges.computedLine < line);
        for (; delta >= 64; delta >>= 6)
            result.append(64 | (delta & 63));
        if (hasLine)
            result.append(delta);
    }
    return result.finish();
}

PyCode* PyCode::create(const Parts& parts)
{
    PyCode* code = TRY(TRY(createWithoutContents(parts, parts.localKinds->span()))->setContents(parts));
    return tellWatchers(WatchedCode, 0, code), code;
}
PyCode* PyCode::createWithoutContents(const Parts& parts, Bytes localKinds)
{
    if (parts.argCount < parts.positionalOnlyCount || (parts.positionalOnlyCount | parts.keywordOnlyCount | parts.stackSize | parts.flags) < 0)
        return badInternalCall();
    auto* code = make<PyCode>(ty().code);
    ++rt().vm.codeCreationCount;
    code->flags = parts.flags;
    code->firstLine = parts.firstLine;
    code->argCount = parts.argCount;
    code->positionalOnlyCount = parts.positionalOnlyCount;
    code->keywordOnlyCount = parts.keywordOnlyCount;
    code->stackSize = std::max(parts.stackSize, 1);
    for (uint8_t kind : localKinds) {
        code->localCount += !!(kind & CO_FAST_LOCAL);
        code->cellCount += !!(kind & CO_FAST_CELL);
        code->freeCount += (kind & (CO_FAST_LOCAL | CO_FAST_CELL | CO_FAST_FREE)) == CO_FAST_FREE;
    }
    if (std::max(code->argCount, code->keywordOnlyCount) > code->localCount || code->parameterCount() > code->localCount)
        return valueError("code: co_varnames is too small");
    auto interned = [](JSValue name) { return name.isString() ? intern(asStr(name)) : name; };
    code->filename = interned(parts.filename);
    code->name = interned(parts.name);
    code->qualname = interned(parts.qualname);
    return code;
}

PyCode* PyCode::setContents(const Parts& parts)
{
    if (parts.localNames->size() != parts.localKinds->size())
        return badInternalCall();
    if (parts.code->size() % 2)
        return valueError("code: co_code is malformed");
    TRY(internNames(parts.names) && internConstants(parts.constants) && internNames(parts.localNames));
    code = normalized(parts.code, parts.flags);
    lineTable = parts.lineTable;
    exceptionTable = parts.exceptionTable;
    constants = parts.constants;
    names = parts.names;
    localNames = parts.localNames;
    localKinds = parts.localKinds;
    if (!rt().config.hasDebugRanges)
        lineTable = OWN(TRY(withoutColumns(this)));
    for (const uint8_t* unit = code->data(); firstTraceable < unitCount() && (unit[0] != static_cast<uint8_t>(Op::RESUME) || (unit[1] & RESUME_OPARG_LOCATION_MASK) == RESUME_AT_GEN_EXPR_START); unit += 2)
        ++firstTraceable;
    return this;
}

PyCode* PyCode::createEmpty(JSValue filename, JSValue name, int firstLine)
{
    return create({ filename, name, name, 0, newBytes(std::string_view("\x80\0\0\0\x50\0\x67\1", 8)), firstLine, newBytes(std::string_view("\xeb\0", 2)), emptyTuple(), emptyTuple(), emptyTuple(), emptyBytes(), 0, 0, 0, 1, emptyBytes() });
}

bool PyCode::Ranges::next()
{
    if (cursor >= limit)
        return false;
    auto byte = [&] -> int { return cursor < limit ? *cursor++ : 0; };
    auto varint = [&] {
        unsigned value = 0;
        for (unsigned shift = 0, read = 64; read & 64; shift += 6)
            value |= shift < 32 ? ((read = byte()) & 63) << shift : read = 0;
        return static_cast<int>(value);
    };
    int kind = (firstByte = byte()) >> 3 & 15;
    start = std::exchange(end, end + ((firstByte & 7) + 1) * 2);
    if (kind == LOCATION_NONE)
        position = { };
    else if (kind >= LOCATION_NO_COLUMNS) {
        unsigned delta = varint();
        computedLine += delta & 1 ? -(delta >> 1) : delta >> 1;
        position = kind == LOCATION_LONG ? Position { computedLine, computedLine + varint(), varint() - 1, varint() - 1 } : Position { computedLine, computedLine };
    } else if (kind >= LOCATION_ONE_LINE0)
        position = { computedLine += kind - LOCATION_ONE_LINE0, computedLine, byte(), byte() };
    else {
        int second = byte();
        position = { computedLine, computedLine, kind << 3 | second >> 4, (kind << 3 | second >> 4) + (second & 15) };
    }
    while (cursor < limit && !(*cursor & 128))
        ++cursor;
    return true;
}

PyCode::Position PyCode::Ranges::at(int offset)
{
    while (end <= offset)
        TRY(next());
    return position;
}
PyCode::Position PyCode::positionAt(int offset) { return offset < 0 ? Position { firstLine, firstLine, 0, 0 } : Ranges(this).at(offset); }
int PyCode::lineAt(int offset) { return positionAt(offset).line; }

Vector<PyCode::Handler> PyCode::handlers()
{
    Vector<Handler> result;
    Bytes table = exceptionTable->span();
    auto varint = [&] {
        unsigned value = 0;
        for (unsigned read = 64; (read & 64) && !table.empty(); table = table.subspan(1))
            value = value << 6 | ((read = table[0]) & 63);
        return static_cast<int>(value & 0x3fffffff);
    };
    while (!table.empty()) {
        Handler handler { varint(), varint(), varint(), varint() };
        result.append({ handler.start, handler.start + handler.end, handler.target, handler.depth >> 1, !!(handler.depth & 1) });
    }
    return result;
}

PyTuple* PyCode::namesOfKind(uint8_t kind)
{
    PyTuple* result = newTuple(std::ranges::count_if(localKinds->span(), [&](uint8_t other) { return other & kind; }));
    for (int slot = 0, i = 0; slot < slotCount(); ++slot) {
        if (kindOf(slot) & kind)
            result->set(i++, localNames->at(slot));
    }
    return result;
}

JSValue commonConstant(int index)
{
    switch (index) {
    case CONSTANT_BUILTIN_ALL:
        return rt().initialBuiltins->get(ID(all));
    case CONSTANT_BUILTIN_ANY:
        return rt().initialBuiltins->get(ID(any));
    default:
        return std::array<JSValue, NUM_COMMON_CONSTANTS> { ty().AssertionError, ty().NotImplementedError, ty().tuple, { }, { }, ty().list, ty().set, None, emptyStr(), True, False, jsNumber(-1) }[index];
    }
}

JSValue constantKey(JSValue value)
{
    if (isNone(value) || value == ellipsis() || isExactInt(value) || value.isString() || isCode(value))
        return value;
    if (value.isBoolean() || isExactBytes(value))
        return tupleOf(typeOf(value), value);
    if (isExactFloat(value))
        return tupleOf(typeOf(value), value, pyBool(std::signbit(floatValue(value))));
    if (isExactly(value, ty().complex))
        return tupleOf(typeOf(value), value, pyBool(std::signbit(as<PyComplex>(value)->real)), pyBool(std::signbit(as<PyComplex>(value)->imag)));
    TRY(checkStack(" while comparing constants"));
    if (isSlice(value))
        return tupleOf(newSlice(TRY(constantKey(as<PySlice>(value)->start)), TRY(constantKey(as<PySlice>(value)->stop)), TRY(constantKey(as<PySlice>(value)->step))), value);
    if (!isExactTuple(value) && !isExactFrozenSet(value))
        return tupleOf(idOf(value), value);
    PyTuple* keys = newTuple(TRY(toTuple(value))->span());
    for (ssize i = 0; i < keys->size(); ++i)
        keys->set(i, TRY(constantKey(keys->at(i))));
    return tupleOf(isExactTuple(value) ? keys : JSValue(TRY(newFrozenSet(keys))), value);
}

PY_TYPE(line_iterator, "line_iterator", PyIndexIterator, object)
PY_TYPE(positions_iterator, "positions_iterator", PyIndexIterator, object)
SLOT(line_iterator, tp_iternext)(PyIndexIterator* self) { return self->index < asList(self->sequence)->size() ? asList(self->sequence)->at(self->index++) : JSValue(); }
SHARE(positions_iterator, line_iterator, tp_iternext)

static JSValue numberOrNone(int number) { return number == -1 ? None : jsNumber(number); }

static PyTuple* copyOfNames(PyTuple* names)
{
    PyTuple* result = newTuple(names ? names->size() : 0);
    for (ssize i = 0; i < result->size(); ++i)
        result->set(i, TRY(isStr(names->at(i)) ? asStr(names->at(i)) : typeError("name tuples must contain only strings, not '%.500s'", names->at(i))));
    return result;
}

static bool auditNew(const PyCode::Parts& parts, int localCount)
{
    return AUDIT("code.__new__", parts.code, parts.filename, parts.name, jsNumber(parts.argCount), jsNumber(parts.positionalOnlyCount), jsNumber(parts.keywordOnlyCount), jsNumber(localCount), jsNumber(parts.stackSize), jsNumber(parts.flags));
}

static JSValue createFrom(PyCode::Parts parts, int localCount, PyTuple* locals, PyTuple* frees, PyTuple* cells)
{
    TRY(internNames(locals) && internNames(cells));
    PyList* names = newList(locals->span());
    BytesBuilder kinds;
    kinds.appendRepeated(CO_FAST_LOCAL, locals->size());
    for (JSValue name : *cells) {
        if (auto* found = std::ranges::find(*locals, name); found != locals->end())
            kinds.data()[found - locals->begin()] |= CO_FAST_CELL;
        else if (names->append(name))
            kinds.append(CO_FAST_CELL);
    }
    TRY(names->extend(frees->span()));
    kinds.appendRepeated(CO_FAST_FREE, frees->size());
    for (int unit = 0; !(parts.flags & CO_OPTIMIZED) && unit < parts.code->size() / 2;) {
        auto instruction = PyCode::instructionAt(parts.code->span().first(parts.code->size() & ~1), unit);
        unit = instruction.next;
        if (instruction.op != Op::LOAD_FAST_AND_CLEAR)
            continue;
        if (!isValidIndex(instruction.arg, kinds.size()))
            return valueError("code: LOAD_FAST_AND_CLEAR oparg %d out of range", instruction.arg);
        kinds.data()[instruction.arg] |= CO_FAST_HIDDEN;
    }
    parts.localNames = names->toTuple();
    parts.localKinds = TRY(kinds.finish());
    PyCode* code = TRY(PyCode::create(parts));
    return localCount == locals->size() ? code : valueError("code: co_nlocals != len(co_varnames)");
}

PY_TYPE(code, "code", PyCode, object)
NEW(code)(PyType*, int argCount, int positionalOnlyCount, int keywordOnlyCount, int localCount, int stackSize, int flags, PyBytes* code, PyTuple* constants, PyTuple* names, PyTuple* locals,
    StrObject filename, StrObject name, StrObject qualname, int firstLine, PyBytes* lineTable, PyBytes* exceptionTable, PyTuple* frees = nullptr, PyTuple* cells = nullptr)
{
    PyCode::Parts parts { filename, name, qualname, flags, code, firstLine, lineTable, constants, names, nullptr, nullptr, argCount, positionalOnlyCount, keywordOnlyCount, stackSize, exceptionTable };
    TRY(auditNew(parts, localCount));
    if ((argCount | positionalOnlyCount | keywordOnlyCount | localCount) < 0)
        return valueError("code: %s must not be negative", argCount < 0 ? "argcount" : positionalOnlyCount < 0 ? "posonlyargcount" : keywordOnlyCount < 0 ? "kwonlyargcount" : "nlocals");
    parts.names = TRY(copyOfNames(names));
    return createFrom(parts, localCount, TRY(copyOfNames(locals)), TRY(copyOfNames(frees)), TRY(copyOfNames(cells)));
}
SLOT(code, tp_repr)(PyCode* self) { return format("<code object %U at %p, file \"%U\", line %d>", self->name, self, self->filename, self->firstLine ?: -1); }
static PyTuple* essenceOf(PyCode* self, JSValue constants)
{
    return tupleOf(self->name, jsNumber(self->argCount), jsNumber(self->positionalOnlyCount), jsNumber(self->keywordOnlyCount), jsNumber(self->flags), jsNumber(self->firstLine), self->code,
        TRY(constants), self->names, self->localNames, self->lineTable, self->exceptionTable);
}
SLOT(code, tp_hash)(PyCode* self) { return hash(essenceOf(self, self->constants)); }
SLOT(code, tp_richcompare)(PyCode* self, JSValue other, CompareOp op)
{
    if ((op != EQ && op != NE) || !isCode(other))
        return NotImplemented;
    return richCompare(TRY(essenceOf(self, constantKey(self->constants))), TRY(essenceOf(as<PyCode>(other), constantKey(as<PyCode>(other)->constants))), op);
}
DEF(code, __sizeof__)(PyCode* self) { return pyInt(roundUpToMultipleOf<8>(ty().code->basicSize + self->code->size())); }
DEF(code, co_lines)(PyCode* self)
{
    PyList* lines = newList();
    PyCode::Ranges ranges(self);
    for (bool hasMore = ranges.next(); hasMore;) {
        int start = ranges.start;
        int line = ranges.position.line;
        while ((hasMore = ranges.next()) && ranges.position.line == line) { }
        TRY(lines->append(tupleOf(jsNumber(start), jsNumber(hasMore ? ranges.start : ranges.end), numberOrNone(line))));
    }
    return PyIndexIterator::create(TYPE(line_iterator), lines);
}
DEF(code, co_branches)(PyCode* self)
{
    PyList* branches = newList();
    auto add = [&](int source, int notTaken, int taken) { branches->append(tupleOf(jsNumber(source * 2), jsNumber(notTaken * 2), jsNumber(taken * 2))); };
    for (int unit = 0; unit < self->unitCount();) {
        auto instruction = self->instructionAt(unit);
        unit = instruction.next;
        if (instruction.op == Op::FOR_ITER)
            add(instruction.unit, unit, instruction.jumpTarget() + 2);
        else if (isConditionalJump(instruction.op))
            add(instruction.unit, unit + 1, instruction.jumpTarget());
        else if (instruction.op == Op::END_ASYNC_FOR)
            add(instruction.jumpTarget(), instruction.jumpTarget() + 2, unit);
    }
    return PyIndexIterator::create(TYPE(line_iterator), branches);
}
DEF(code, co_positions)(PyCode* self)
{
    PyList* positions = newList();
    for (PyCode::Ranges ranges(self); ranges.next();) {
        auto [line, endLine, column, endColumn] = ranges.position;
        PyTuple* position = tupleOf(numberOrNone(line), numberOrNone(endLine), numberOrNone(column), numberOrNone(endColumn));
        for (int offset = ranges.start; offset < ranges.end; offset += 2)
            TRY(positions->append(position));
    }
    return PyIndexIterator::create(TYPE(positions_iterator), positions);
}
DEF(code, replace, "replace($self, /, *, co_argcount=<unrepresentable>, co_posonlyargcount=<unrepresentable>, co_kwonlyargcount=<unrepresentable>, co_nlocals=<unrepresentable>, co_stacksize=<unrepresentable>, co_flags=<unrepresentable>, co_firstlineno=<unrepresentable>, co_code=<unrepresentable>, co_consts=<unrepresentable>, co_names=<unrepresentable>, co_varnames=<unrepresentable>, co_freevars=<unrepresentable>, co_cellvars=<unrepresentable>, co_filename=<unrepresentable>, co_name=<unrepresentable>, co_qualname=<unrepresentable>, co_linetable=<unrepresentable>, co_exceptiontable=<unrepresentable>)")(
    PyCode* self, Opt<int> argCount, Opt<int> positionalOnlyCount, Opt<int> keywordOnlyCount, Opt<int> localCount, Opt<int> stackSize, Opt<int> flags, Opt<int> firstLine, PyBytes* code, PyTuple* constants,
    PyTuple* names, PyTuple* locals, PyTuple* frees, PyTuple* cells, StrObject filename, StrObject name, StrObject qualname, PyBytes* lineTable, PyBytes* exceptionTable)
{
    for (auto [value, parameter] : { std::pair { argCount, "argcount" }, { positionalOnlyCount, "posonlyargcount" }, { keywordOnlyCount, "kwonlyargcount" }, { localCount, "nlocals" }, { stackSize, "stacksize" }, { flags, "flags" }, { firstLine, "firstlineno" } }) {
        if (value.value_or(0) < 0)
            return valueError("co_%s must be a positive integer", parameter);
    }
    PyCode::Parts parts { filename.value ?: self->filename.get(), name.value ?: self->name.get(), qualname.value ?: self->qualname.get(), flags.value_or(self->flags), code ?: self->code.get(),
        firstLine.value_or(self->firstLine), lineTable ?: self->lineTable.get(), constants ?: self->constants.get(), names ?: self->names.get(), nullptr, nullptr, argCount.value_or(self->argCount),
        positionalOnlyCount.value_or(self->positionalOnlyCount), keywordOnlyCount.value_or(self->keywordOnlyCount), stackSize.value_or(self->stackSize), exceptionTable ?: self->exceptionTable.get() };
    TRY(auditNew(parts, localCount.value_or(self->localCount)));
    return createFrom(parts, localCount.value_or(self->localCount), locals ?: self->namesOfKind(CO_FAST_LOCAL), frees ?: self->namesOfKind(CO_FAST_FREE), cells ?: self->namesOfKind(CO_FAST_CELL));
}
DEF(code, _varname_from_oparg)(PyCode* self, int index) { return isValidIndex(index, self->slotCount()) ? self->localNames->at(index) : indexError("tuple index out of range"); }
ALIAS(code, __replace__, code, replace)
MEMBER(code, co_argcount, argCount)
MEMBER(code, co_posonlyargcount, positionalOnlyCount)
MEMBER(code, co_kwonlyargcount, keywordOnlyCount)
MEMBER(code, co_stacksize, stackSize)
MEMBER(code, co_flags, flags)
MEMBER(code, co_nlocals, localCount)
GETTER(code, co_consts)(PyCode* self) { return self->constants; }
GETTER(code, co_names)(PyCode* self) { return self->names; }
MEMBER(code, co_filename, filename)
MEMBER(code, co_name, name)
MEMBER(code, co_qualname, qualname)
MEMBER(code, co_firstlineno, firstLine)
GETTER(code, co_linetable)(PyCode* self) { return self->lineTable; }
GETTER(code, co_exceptiontable)(PyCode* self) { return self->exceptionTable; }
GETTER(code, _co_code_adaptive)(PyCode* self) { return self->code; }
GETTER(code, co_varnames)(PyCode* self) { return self->namesOfKind(CO_FAST_LOCAL); }
GETTER(code, co_cellvars)(PyCode* self) { return self->namesOfKind(CO_FAST_CELL); }
GETTER(code, co_freevars)(PyCode* self) { return self->namesOfKind(CO_FAST_FREE); }
GETTER(code, co_code)(PyCode* self) { return self->code; }

// marshal

constexpr int marshalVersion = 6;
constexpr int maxMarshalDepth = 2000;
constexpr uint8_t referenceFlag = 0x80;
static PyBytes* marshal(JSValue, int version, bool allowCode);

struct Marshaller {
    static Failure unmarshallable() { return valueError("unmarshallable object"); }
    void writeInt(int32_t value) { output.append(asByteSpan(value)); }
    bool writeSize(char type, size_t size)
    {
        output.append(type);
        type == ')' || type == 'z' || type == 'Z' ? output.append(size) : writeInt(size);
        return size <= INT32_MAX || unmarshallable();
    }
    bool writeBytes(char type, Bytes bytes)
    {
        TRY(writeSize(type, bytes.size()));
        output.append(bytes);
        return true;
    }
    void writeFloat(double value)
    {
        if (version > 1)
            return output.append(asByteSpan(value));
        std::string text = doubleToString(value, 'g', 17, 0);
        output.append(text.size());
        output.append(text);
    }
    bool writeLong(JSValue value)
    {
        int64_t count = (bitLength(value) + 14) / 15;
        std::vector<uint8_t> bytes(count * 2 + 4);
        TRY(intToByteArray(TRY(absolute(value)), bytes, true, false));
        output.append('l');
        writeInt(count * intSign(value));
        for (int64_t bit = 0; bit < count * 15; bit += 15)
            output.append(asByteSpan(static_cast<uint16_t>(WTF::unalignedLoad<uint32_t>(&bytes[bit / 8]) >> bit % 8 & 0x7fff)));
        return true;
    }
    bool writeAll(Values values) { return std::ranges::all_of(values, [&](JSValue value) { return write(value); }); }
    bool writeAll(std::initializer_list<JSValue> values) { return writeAll(Values(values)); }

    bool write(JSValue value)
    {
        SetForScope scope(depth, depth + 1);
        if (depth > maxMarshalDepth || !vm().isSafeToRecurseSoft())
            return valueError("object too deeply nested to marshal");
        if (char type = !value ? '0' : isNone(value) ? 'N' : value == ty().StopIteration ? 'S' : value == ellipsis() ? '.' : value.isFalse() ? 'F' : value.isTrue() ? 'T' : 0) {
            output.append(type);
            return true;
        }
        if (version < 3)
            return writeContents(value);
        uint64_t key = value.isString() ? std::bit_cast<uint64_t>(implOf(asStr(value))) : JSValue::encode(canonical(value)) + value.isInt32();
        bool cannotRecur = isCode(value) || isSlice(value) || isFrozenDict(value);
        if (auto entry = references.add(key, cannotRecur ? ~references.size() : references.size()); !entry.isNewEntry)
            return entry.iterator->value < 0 ? unmarshallable() : writeSize('r', entry.iterator->value);
        ssize start = output.size();
        TRY(writeContents(value));
        if (!output.hasOverflowed())
            output.data()[start] |= referenceFlag;
        if (cannotRecur)
            references.find(key)->value ^= -1;
        kept.appendWithCrashOnOverflow(value);
        return true;
    }

    bool writeContents(JSValue value)
    {
        if (isExactInt(value)) {
            if (!(value = exactInt(value)).isInt32())
                return writeLong(value);
            output.append('i');
            writeInt(value.asInt32());
        } else if (isExactFloat(value)) {
            output.append(version > 1 ? 'g' : 'f');
            writeFloat(floatValue(value));
        } else if (isExactly(value, ty().complex)) {
            output.append(version > 1 ? 'y' : 'x');
            writeFloat(as<PyComplex>(value)->real);
            writeFloat(as<PyComplex>(value)->imag);
        } else if (value.isString()) {
            JSString* string = asStr(value);
            const char* types = version < 3 ? "uu" : version < 4 || !isASCII(string) ? "ut" : string->length() < 256 ? "zZ" : "aA";
            return writeBytes(types[isInterned(string)], TRY(encodeUTF8(string, "surrogatepass"))->span());
        } else if (isExactTuple(value))
            return writeSize(version >= 4 && asTuple(value)->size() < 256 ? ')' : '(', asTuple(value)->size()) && writeAll(asTuple(value)->span());
        else if (shownTypeOf(value) == ty().list && givesList(value))
            return writeSize('[', asList(value)->size()) && writeAll(TRY(asList(value)->toTuple())->span());
        else if (isExactAnyDict(value)) {
            if (isFrozenDict(value) && version < 6)
                return unmarshallable();
            output.append(isFrozenDict(value) ? '}' : '{');
            for (auto [key, item] : *asDict(value))
                TRY(write(key) && write(item));
            return write({ });
        } else if (isExactAnySet(value)) {
            PyList* items = TRY(toList(value));
            TRY(writeSize(isExactSet(value) ? '<' : '>', items->size()));
            for (ssize i = 0; i < items->size(); ++i)
                items->set(i, tupleOf(TRY_OR(return unmarshallable(), marshal(items->at(i), version, allowsCode)), pyInt(i), items->at(i)));
            if (items->size() != as<PySet>(value)->size())
                return runtimeError("set changed size during iteration");
            return items->sort() && std::ranges::all_of(items->span(), [&](JSValue item) { return write(asTuple(item)->at(2)); });
        } else if (isCode(value)) {
            if (!allowsCode)
                return valueError("marshalling code objects is disallowed");
            auto* code = as<PyCode>(value);
            output.append('c');
            for (int number : { code->argCount, code->positionalOnlyCount, code->keywordOnlyCount, code->stackSize, code->flags })
                writeInt(number);
            TRY(writeAll({ code->code, code->constants, code->names, code->localNames, code->localKinds, code->filename, code->name, code->qualname }));
            writeInt(code->firstLine);
            return writeAll({ code->lineTable, code->exceptionTable });
        } else if (isSlice(value) && version >= 5) {
            output.append(':');
            return writeAll({ as<PySlice>(value)->start, as<PySlice>(value)->stop, as<PySlice>(value)->step });
        } else {
            Buffer buffer;
            return buffer.acquire(value) ? writeBytes('s', buffer.span()) : unmarshallable();
        }
        return true;
    }

    int version;
    bool allowsCode;
    int depth { 0 };
    BytesBuilder output;
    UncheckedKeyHashMap<uint64_t, int, DefaultHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>> references; // Complemented while the object is incomplete.
    MarkedArgumentBuffer kept;
};

static PyBytes* marshal(JSValue value, int version, bool allowCode)
{
    TRY(AUDIT("marshal.dumps", value, jsNumber(version)));
    Marshaller marshaller { version, allowCode };
    TRY(marshaller.write(value));
    return marshaller.output.finish();
}

PyBytes* marshal(JSValue value) { return marshal(value, marshalVersion, true); }

struct Unmarshaller {
    static Failure bad(const char* what) { return valueError("bad marshal data (%s)", what); }
    std::optional<Bytes> readBytes(ssize count, const char* message = "marshal data too short")
    {
        if (!file && !stream) {
            if (count > std::ssize(input))
                return raise(ty().EOFError, message);
            return std::exchange(input, input.subspan(count)).first(count);
        }
        PyBytes* buffer = TRY(newBytes(count));
        ssize read = stream ? fread(buffer->data(), 1, count, stream) : TRY(toSize(TRY(callAttr(file, ID(readinto), newMemoryView(buffer, buffer->data(), count, false))), ty().ValueError));
        if (read != count)
            return read > count ? valueError("read() returned too much data: %zd bytes requested, %zd returned", count, read) : raise(ty().EOFError, "EOF read where not expected");
        return buffer->span();
    }
    template<typename T> std::optional<T> read() { return WTF::unalignedLoad<T>(TRY(sizeof(T) == 1 ? readBytes(1, "EOF read where not expected") : readBytes(sizeof(T))).data()); }
    Size readSize(const char* what)
    {
        int32_t size = TRY(read<int32_t>());
        return size < 0 ? valueError("bad marshal data (%s size out of range)", what) : Size(size);
    }
    std::optional<double> readFloat(bool isBinary)
    {
        if (isBinary)
            return read<double>();
        std::string_view text = textOf(TRY(readBytes(TRY(read<uint8_t>()))));
        size_t parsed;
        double value = parseDouble(text = text.substr(0, text.find('\0')), parsed);
        return parsed && parsed == text.size() ? std::optional(value) : valueError("could not convert string to float: '%.200s'", text);
    }
    JSValue readLong()
    {
        int32_t count = TRY(read<int32_t>());
        if (count == INT32_MIN)
            return bad("long size out of range");
        BytesBuilder bytes;
        uint32_t pending = 0;
        for (int i = std::abs(count), bits = 0; i--;) {
            int16_t digit = TRY(read<int16_t>());
            if (digit < 0 || (!digit && !i))
                return bad(digit ? "digit out of range in long" : "unnormalized long data");
            for (pending |= digit << std::exchange(bits, bits + 15); bits >= 8; bits -= 8, pending >>= 8)
                bytes.append(pending);
        }
        bytes.append(pending);
        JSValue magnitude = TRY(intFromByteArray(bytes.span(), true, false));
        return count < 0 ? negative(magnitude) : magnitude;
    }
    JSValue readItem(const char* container)
    {
        JSValue value = readObject();
        return value || hasError() ? value : typeError("NULL object in marshal data for %s", container);
    }

    JSValue readObject()
    {
        int type = TRY_OR(return errorMatches(ty().EOFError) ? raise(ty().EOFError, "EOF read where object expected") : Failure(), read<uint8_t>());
        SetForScope scope(depth, depth + 1);
        if (depth > maxMarshalDepth || !vm().isSafeToRecurseSoft())
            return valueError("recursion limit exceeded");
        if (!(type & referenceFlag) || strchr("0NS.FTr", type & ~referenceFlag))
            return readContents(type & ~referenceFlag, -1);
        ssize index = references->size();
        TRY(references->append(None));
        return remember(TRY(readContents(type & ~referenceFlag, index)), index);
    }
    template<typename T> T remember(T object, ssize index)
    {
        if (index >= 0)
            references->set(index, object);
        return object;
    }
    bool readItems(ssize count, const char* container, const auto& add)
    {
        for (ssize i = 0; i < count; ++i)
            TRY(add(i, TRY(readItem(container))));
        return true;
    }

    JSValue readContents(char type, ssize index)
    {
        switch (type) {
        case '0': return { };
        case 'N': return None;
        case 'S': return ty().StopIteration;
        case '.': return ellipsis();
        case 'F': return False;
        case 'T': return True;
        case 'i': return jsNumber(TRY(read<int32_t>()));
        case 'I': return pyInt(TRY(read<int64_t>()));
        case 'l': return readLong();
        case 'f': case 'g': return pyFloat(TRY(readFloat(type == 'g')));
        case 'x': case 'y': return newComplex({ TRY(readFloat(type == 'y')), TRY(readFloat(type == 'y')) });
        case 's': return newBytes(TRY(readBytes(TRY(readSize("bytes object")))));
        case 'a': return decodeLatin1(TRY(readBytes(TRY(readSize("string")))));
        case 'A': return intern(byteCast<Latin1Character>(TRY(readBytes(TRY(readSize("string"))))));
        case 'z': return decodeLatin1(TRY(readBytes(TRY(read<uint8_t>()))));
        case 'Z': return intern(byteCast<Latin1Character>(TRY(readBytes(TRY(read<uint8_t>())))));
        case 'u': return decodeUTF8(TRY(readBytes(TRY(readSize("string")))), "surrogatepass");
        case 't': return intern(asStr(TRY(readContents('u', -1))));
        case '(': case ')': {
            ssize size = type == ')' ? TRY(read<uint8_t>()) : TRY(readSize("tuple"));
            PyTuple* tuple = remember(TRY(newTuple(file || stream ? size : std::min(size, std::ssize(input) + 1))), index); // The input ends earlier.
            std::fill_n(tuple->data(), tuple->size(), None);
            return readItems(tuple->size(), "tuple", [&](ssize i, JSValue item) { return tuple->set(i, item), true; }) ? tuple : nullptr;
        }
        case '[': {
            PyList* list = remember(newList(), index);
            return readItems(TRY(readSize("list")), "list", [&](ssize, JSValue item) { return list->append(item); }) ? list : nullptr;
        }
        case '<': case '>': {
            PySet* set = type == '<' ? remember(newSet(), index) : newFrozenSet();
            return readItems(TRY(readSize("set")), "set", [&](ssize, JSValue item) { return set->add(item); }) ? set : nullptr;
        }
        case '{': case '}': {
            PyDict* dict = remember(newDict(), type == '{' ? index : -1);
            for (auto [key, value, mark] = std::tuple<JSValue, JSValue, PoolMark> { }; (key = readObject()) && (value = readObject()); mark.reset())
                TRY(dict->set(key, value));
            return hasError() ? JSValue() : type == '{' ? dict : call(ty().frozendict, dict);
        }
        case ':': {
            JSValue start = TRY(readObject());
            JSValue stop = TRY(readObject());
            return newSlice(start, stop, TRY(readObject()));
        }
        case 'r': {
            int32_t number = TRY(read<int32_t>());
            return isValidIndex(number, references->size()) && !isNone(references->at(number)) ? references->at(number) : bad("invalid reference");
        }
        case 'c': return allowsCode ? readCode() : valueError("unmarshalling code objects is disallowed");
        default: return bad("unknown type code");
        }
    }

    PyCode* readCode()
    {
        int numbers[6];
        JSValue objects[10];
        for (int i = 0; i < 5; ++i)
            numbers[i] = TRY(read<int32_t>());
        for (int i = 0; i < 10; ++i) {
            if (i == 8)
                numbers[5] = TRY(read<int32_t>());
            objects[i] = TRY(readItem("code object"));
        }
        for (int i = 0; auto* check : { isBytes, isTuple, isTuple, isTuple, isBytes, isStr, isStr, isStr, isBytes, isBytes })
            TRY(check(objects[i++]) || badInternalCall());
        auto [argCount, positionalOnlyCount, keywordOnlyCount, stackSize, flags, firstLine] = numbers;
        auto [code, constants, names, localNames, localKinds, filename, name, qualname, lineTable, exceptionTable] = objects;
        return PyCode::create({ filename, name, qualname, flags, asBytesObject(code), firstLine, asBytesObject(lineTable), asTuple(constants), asTuple(names), asTuple(localNames), asBytesObject(localKinds),
            argCount, positionalOnlyCount, keywordOnlyCount, stackSize, asBytesObject(exceptionTable) });
    }

    Bytes input;
    JSValue file;
    bool allowsCode;
    FILE* stream { nullptr };
    int depth { 0 };
    PyList* references { newList() };
};

JSValue unmarshal(Bytes input) { return AUDIT("marshal.loads", newBytes(input)) ? Unmarshaller { input, { }, true }.readItem("object") : JSValue(); }

// Most functions of a module are never called.
struct MarshalledCode : JSCell {
    PY_CELL(MarshalledCode, JSCell)
    PY_FIELDS(Unowned<PyBytes*>, owner, ValueArray*, references, Unowned<JSValue>, originalFilename)
    MarshalledCode(VM& vm, Structure* structure) : Base(vm, structure) { }
    struct Position {
        unsigned offset;
        unsigned reference; // The number of the next one.
    };
    struct Extent {
        Position start, localKinds, end;
    };
    struct Shape {
        uint8_t height { 0 };
        bool hasCode { false }, hasOnlyText { true };
    };
    static constexpr unsigned incomplete = 1u << 31;

    template<typename T = uint32_t> T take(Position& at) { return WTF::unalignedLoad<T>(data.data() + std::exchange(at.offset, at.offset + sizeof(T))); }
    enum Kind : uint8_t { IsRemembered = 1, IsText = 2, IsTuple = 4, IsBytes = 8, HasItems = 16 };
    static constexpr auto kinds = [] {
        std::array<uint8_t, 256> result;
        for (int tag = 0; tag < 256; ++tag) {
            auto isIn = [&](std::string_view types) { return types.contains(static_cast<char>(tag & ~referenceFlag)); };
            result[tag] = ((tag & referenceFlag) && !isIn("NS.FTr")) * IsRemembered | isIn("aAutzZ") * IsText | isIn("()") * IsTuple | isIn("s") * IsBytes | isIn("()>:") * HasItems;
        }
        return result;
    }();
    static bool isRemembered(uint8_t tag) { return kinds[tag] & IsRemembered; }
    JSValue remembered(unsigned i) { return (kinds[data.data()[offsets[i]]] & IsText) || !references->data()[i] || !references->data()[i].isObject() || !isDead(references->data()[i].asCell()) ? references->data()[i] : JSValue(); }
    Unmarshaller readerAt(Position at) { return { data.subspan(at.offset), { }, false, nullptr, 0, nullptr }; }
    Extent& extentAt(Position at) { return *std::ranges::lower_bound(extents, at.offset, { }, [](auto& extent) { return extent.start.offset; }); }

    Bytes itemsAt(Position at) // As many bytes as there are items.
    {
        if ((take<uint8_t>(at) & ~referenceFlag) == 'r')
            at.offset = offsets[take(at)] + 1;
        unsigned count = (data[at.offset - 1] & ~referenceFlag) == ')' ? take<uint8_t>(at) : take(at);
        return data.subspan(at.offset, count);
    }
    bool isConsistent(Extent extent, Position localNames)
    {
        int64_t numbers[5];
        std::ranges::generate(numbers, [&] { return take<int32_t>(extent.start); });
        auto [argCount, positionalOnlyCount, keywordOnlyCount, stackSize, flags] = numbers;
        Bytes kinds = itemsAt(extent.localKinds);
        return std::ranges::min(numbers) >= 0 && argCount >= positionalOnlyCount && !(itemsAt(extent.start).size() % 2) && itemsAt(localNames).size() == kinds.size()
            && argCount + keywordOnlyCount + !!(flags & CO_VARARGS) + !!(flags & CO_VARKEYWORDS) <= std::ranges::count_if(kinds, [](uint8_t kind) { return kind & CO_FAST_LOCAL; });
    }

    // Returns the type. The first time, it makes the tables, and makes sure that reading is not going to fail.
    template<bool isFirst = false> char skip(Position& at, int depth = 0)
    {
        auto has = [&](size_t count) { return !isFirst || count <= data.size() - at.offset; };
        auto advance = [&](size_t count) { return has(count) && (at.offset += count); };
        TRY(has(1) && depth < 200);
        uint8_t tag = take<uint8_t>(at);
        char type = tag & ~referenceFlag;
        unsigned reference = at.reference;
        Shape shape = lastShape = { };
        if (isRemembered(tag) && ++at.reference && isFirst)
            offsets.append((at.offset - 1) | incomplete), shapes.append(shape);
        if (isFirst && (type == 'l' || type == 'u' || type == 't') && !SUCCEEDS(readerAt(at).readContents(type, -1)))
            return clearError(), 0;
        switch (type) {
        case 'N': case 'S': case '.': case 'F': case 'T': return type;
        case 'r':
            reference = TRY(has(4)) ? take(at) : 0;
            TRY(reference < offsets.size() && offsets[reference] < incomplete);
            lastShape = isFirst ? shapes[reference] : shape;
            return data[offsets[reference]] & ~referenceFlag;
        case 'i': case 'g': case 'y': TRY(advance(type == 'i' ? 4 : type == 'g' ? 8 : 16)); break;
        case 'l': TRY(has(4) && advance(2 * std::abs<int64_t>(take<int32_t>(at)))); break;
        case 's': case 'a': case 'A': case 'u': case 't': TRY(has(4) && advance(take(at))); break;
        case 'z': case 'Z': TRY(has(1) && advance(take<uint8_t>(at))); break;
        case '(': case ')': case '>': case ':':
            for (unsigned count = TRY(has(4)) && type == ':' ? 3 : type == ')' ? take<uint8_t>(at) : take(at); count--;) {
                if (char item = TRY(skip<isFirst>(at, depth + 1)); isFirst)
                    shape = { std::max<uint8_t>(shape.height, lastShape.height + 1), shape.hasCode || lastShape.hasCode, shape.hasOnlyText && (kinds[item] & IsText) };
            }
            TRY(shape.height < 32 && !(shape.hasCode && type == '>'));
            break;
        case 'c':
            if (size_t index = extents.size(); isFirst) {
                extents.append({ at, at, at });
                TRY(advance(20));
                Position localNames;
                for (int i = 0; Kind kind : { IsBytes, IsTuple, IsTuple, IsTuple, IsBytes, IsText, IsText, IsText, IsBytes, IsBytes }) {
                    if (i == 3 || i == 4)
                        (i == 3 ? localNames : extents[index].localKinds) = at;
                    TRY((i != 8 || advance(4)) && (kinds[skip<true>(at, depth + 1)] & kind) && (i++ == 1 || lastShape.hasOnlyText));
                }
                extents[index].end = at;
                TRY(shape.hasCode = isConsistent(extents[index], localNames));
            } else
                at = extentAt(at).end;
            break;
        default: return 0;
        }
        if (lastShape = shape; isFirst && isRemembered(tag))
            offsets[reference] &= ~incomplete, shapes[reference] = shape;
        return type;
    }

    JSValue read(Position& at, JSValue filename)
    {
        uint8_t tag = data[at.offset];
        char type = tag & ~referenceFlag;
        if (type == 'r') {
            unsigned reference = take(at = { at.offset + 1, at.reference });
            Position target { offsets[reference], reference };
            return remembered(reference) ?: read(target, filename);
        }
        unsigned reference = at.reference;
        if (isRemembered(tag) && remembered(reference))
            return skip(at), remembered(reference);
        at = { at.offset + 1, reference + isRemembered(tag) };
        JSValue result;
        if (type == 'Z') {
            unsigned size = take<uint8_t>(at);
            result = intern(byteCast<Latin1Character>(data.subspan(std::exchange(at.offset, at.offset + size), size)));
        } else if (type == 'c')
            result = TRY(readHeader(at, filename));
        else if (kinds[tag] & HasItems) {
            PyTuple* items = TRY(newTuple(type == ':' ? 3 : type == ')' ? take<uint8_t>(at) : take(at)));
            for (ssize i = 0; i < items->size(); ++i)
                items->set(i, TRY(read(at, filename)));
            result = TRY(type == ':' ? newSlice(items->at(0), items->at(1), items->at(2)) : type == '>' ? newFrozenSet(items) : JSValue(items));
            if (std::ranges::none_of(*items, [](JSValue item) { return isCounting(item); }))
                neverCount(result.asCell());
        } else {
            Unmarshaller reader = readerAt(at);
            result = TRY(reader.readContents(type, -1));
            at.offset = reader.input.data() - data.data();
        }
        if (isRemembered(tag))
            references->set(reference, result);
        return result;
    }

    PyCode* readHeader(Position& at, JSValue filename)
    {
        Extent& extent = extentAt(at);
        PyCode::Parts parts { };
        for (int* number : { &parts.argCount, &parts.positionalOnlyCount, &parts.keywordOnlyCount, &parts.stackSize, &parts.flags })
            *number = take(at);
        skip(at = extent.localKinds);
        for (JSValue* text : { &parts.filename, &parts.name, &parts.qualname })
            *text = TRY(read(at, { }));
        if (!filename)
            originalFilename = parts.filename;
        else if (originalFilename == parts.filename)
            parts.filename = filename;
        parts.firstLine = take(at);
        PyCode* code = TRY(PyCode::createWithoutContents(parts, itemsAt(extent.localKinds)));
        code->unread = this;
        code->indexInUnread = &extent - extents.begin();
        at = extent.end;
        return code;
    }

    Position contentsOf(PyCode* code) { return { extents[code->indexInUnread].start.offset + 20, extents[code->indexInUnread].start.reference }; }
    bool readContents(PyCode* code)
    {
        Position at = contentsOf(code);
        JSValue objects[10];
        for (JSValue& object : objects)
            isValidIndex(&object - objects - 5, 3) ? void(skip(at)) : void(object = TRY(read(at = { at.offset + (&object == objects + 8) * 4, at.reference }, code->filename)));
        return code->setContents({ .flags = code->flags, .code = as<PyBytes>(objects[0]), .lineTable = as<PyBytes>(objects[8]), .constants = asTuple(objects[1]), .names = asTuple(objects[2]),
            .localNames = asTuple(objects[3]), .localKinds = as<PyBytes>(objects[4]), .exceptionTable = as<PyBytes>(objects[9]) });
    }
    JSValue firstConstantIfText(PyCode* code)
    {
        Position at = contentsOf(code);
        skip(at);
        uint8_t tag = take<uint8_t>(at);
        at.reference += isRemembered(tag);
        return (tag & ~referenceFlag) == ')' && take<uint8_t>(at) && strchr("aAzZ", data[at.offset] & ~referenceFlag) ? read(at, { }) : JSValue();
    }

    Bytes data;
    Vector<unsigned> offsets; // Of what can be referred to.
    Vector<Extent> extents;
    Vector<Shape> shapes;
    Shape lastShape;
};

JSValue unmarshalLazily(Bytes input, PyBytes* owner)
{
    auto* source = makeCell<MarshalledCode>(plainCellStructure<MarshalledCode>(), sizeof(MarshalledCode));
    source->owner = owner;
    source->data = input;
    MarshalledCode::Position at { };
    if (input.size() >= MarshalledCode::incomplete || rt().watchedKinds || rt().config.bytesWarning || source->skip<true>(at) != 'c')
        return unmarshal(input);
    source->shapes.clear();
    source->references = ValueArray::create(source->offsets.size());
    return AUDIT("marshal.loads", newBytes(input)) ? source->read(at = { }, { }) : JSValue();
}

void finishReading(PyCode* code)
{
    SetForScope runsNoCode(rt().isOnlyLooking, true), needsLittleStack(rt().isReadingCode, true);
    DeferGCForAWhile deferGC(vm());
    SuspendExceptionScope suspendException(vm());
    SetForScope noAttempt(rt().attempt, Runtime::Attempt::None);
    if (!SUCCEEDS(code->unread.take()->readContents(code)))
        printError(), fatalError("bad marshal data");
}

JSValue PyCode::docString()
{
    JSValue first = (unread ? unread->firstConstantIfText(this) : JSValue()) ?: constants->size() ? constants->at(0) : None;
    return isStr(first) ? first : None;
}

PY_MODULE(marshal, "marshal")(PyModule* module) { return module->add("version", marshalVersion); }
DEF(marshal, dumps)(JSValue value, int version = marshalVersion, bool allowCode = true) { return marshal(value, version, allowCode); }
DEF(marshal, dump)(JSValue value, JSValue file, int version = marshalVersion, bool allowCode = true) { return callMethod(file, ID(write), TRY(marshal(value, version, allowCode))); }
DEF(marshal, loads)(Buffer& bytes, bool allowCode)
{
    if (JSValue owner = isExactly(bytes.object, ty().memoryview) ? TRY(getAttr(bytes.object, ID(obj))) : None; allowCode && isBytes(owner))
        return unmarshalLazily(bytes.span(), asBytesObject(owner));
    return AUDIT("marshal.loads", newBytes(bytes.span())) ? Unmarshaller { bytes.span(), { }, allowCode }.readItem("object") : JSValue();
}
JSValue unmarshalFrom(FILE* stream) { return AUDIT("marshal.load") ? Unmarshaller { { }, { }, true, stream }.readItem("object") : JSValue(); }
DEF(marshal, load)(JSValue file, bool allowCode)
{
    if (JSValue data = TRY(callAttr(file, ID(read), jsNumber(0))); !isBytes(data))
        return typeError("file.read() returned not bytes but %.100s", data);
    TRY(AUDIT("marshal.load"));
    return Unmarshaller { { }, file, allowCode }.readItem("object");
}

#include "PyCode.inc"

} // namespace JSC::Py
