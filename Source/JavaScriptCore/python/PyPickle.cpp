#include "config.h"
#include "PyInterop.h"

namespace JSC::Py {

extern TypeSpec pickleBuffer_spec;

enum PickleOpcode : uint8_t {
    MARK = '(', STOP = '.', POP = '0', POP_MARK = '1', DUP = '2', FLOAT = 'F', INT = 'I', BININT = 'J', BININT1 = 'K', LONG = 'L', BININT2 = 'M', NONE = 'N', PERSID = 'P', BINPERSID = 'Q', REDUCE = 'R', STRING = 'S',
    BINSTRING = 'T', SHORT_BINSTRING = 'U', UNICODE = 'V', BINUNICODE = 'X', APPEND = 'a', BUILD = 'b', GLOBAL = 'c', DICT = 'd', EMPTY_DICT = '}', APPENDS = 'e', GET = 'g', BINGET = 'h', INST = 'i', LONG_BINGET = 'j',
    LIST = 'l', EMPTY_LIST = ']', OBJ = 'o', PUT = 'p', BINPUT = 'q', LONG_BINPUT = 'r', SETITEM = 's', TUPLE = 't', EMPTY_TUPLE = ')', SETITEMS = 'u', BINFLOAT = 'G', BINBYTES = 'B', SHORT_BINBYTES = 'C',
    PROTO = 0x80, NEWOBJ, EXT1, EXT2, EXT4, TUPLE1, TUPLE2, TUPLE3, NEWTRUE, NEWFALSE, LONG1, LONG4, SHORT_BINUNICODE, BINUNICODE8, BINBYTES8, EMPTY_SET, ADDITEMS, FROZENSET, NEWOBJ_EX, STACK_GLOBAL, MEMOIZE, FRAME,
    BYTEARRAY8, NEXT_BUFFER, READONLY_BUFFER,
};
constexpr ssize highestProtocol = 5, batchSize = 1000, fastNestingLimit = 50, prefetchSize = 8192 * 16, firstReadSize = 1 << 20, frameSizeTarget = 64 * KB, frameHeaderSize = 9;

PY_STATIC(pickleState, &thisFile)
enum { DispatchTable, ExtensionRegistry, InvertedRegistry, ExtensionCache, NameMapping, ImportMapping, ReverseNameMapping, ReverseImportMapping, Encode, Partial, GetAttr };
static JSValue stateAt(int index) { return asTuple(pickleState())->at(index); }
static JSValue pickleError() { return STATE(newExceptionType("_pickle.PickleError")); }
static JSValue picklingError() { return STATE(newExceptionType("_pickle.PicklingError", pickleError())); }
static JSValue unpicklingError() { return STATE(newExceptionType("_pickle.UnpicklingError", pickleError())); }
template<typename... Arguments> static Failure replaceError(JSValue type, const char* text, const Arguments&... arguments)
{
    PyException* error = takeError();
    raise(type, text, arguments...);
    return chainError(error);
}

static PyList* dottedPath(JSValue name) { return isStr(name) ? split(asStr(name), STR(".")) : typeError("must be str, not %T", name); }
static Maybe follow(JSValue object, PyList* path, bool raises)
{
    for (PoolMark mark; JSValue name : path->span())
        object = TRY_KEEPING_OR(return JSValue(), mark.returning(raises ? TRY(getAttr(object, name)) : TRY(getOptionalAttr(object, name))));
    return object;
}
static bool mapNames(int nameMapping, JSValue& module, JSValue& name)
{
    const char* prefix = nameMapping == NameMapping ? "" : "REVERSE_";
    if (JSValue pair = TRY(asDict(stateAt(nameMapping))->find(tupleOf(module, name)))) {
        if (!isTuple(pair) || asTuple(pair)->size() != 2)
            return runtimeError("_compat_pickle.%sNAME_MAPPING values should be 2-tuples, not %.200s", prefix, pair);
        module = asTuple(pair)->at(0);
        name = asTuple(pair)->at(1);
        return (isStr(module) && isStr(name)) || runtimeError("_compat_pickle.%sNAME_MAPPING values should be pairs of str, not (%.200s, %.200s)", prefix, module, name);
    }
    JSValue mapped = TRY(asDict(stateAt(nameMapping + 1))->find(module));
    return !mapped || isStr(module = mapped) || runtimeError("_compat_pickle.%sIMPORT_MAPPING values should be strings, not %.200s", prefix, mapped);
}
static JSValue moduleNameOf(JSValue global, JSValue name, PyList* path)
{
    if (std::ranges::any_of(path->span(), [](JSValue piece) { return equalStrings(asStr(piece), "<locals>"); }))
        return raise(picklingError(), "Can't pickle local object %R", global);
    JSValue moduleName = unlessNone(TRY(getOptionalAttr(global, ID(__module__))));
    if (moduleName == ID(js) && rt().seesJavaScript)
        moduleName = TRY(getAttr(TRY(call(supportAttr(ID(find_home)), global)), ID(__module__)));
    if (!moduleName) {
        auto defines = [&](JSValue candidate, JSValue module) -> Truth {
            return !isNone(module) && !(isStr(candidate) && (equalStrings(asStr(candidate), "__main__") || equalStrings(asStr(candidate), "__mp_main__"))) && isSame(TRY(follow(module, path, false)), global);
        };
        if (JSValue modules = TRY(sysAttr(ID(modules))); isExactDict(modules)) {
            for (auto [candidate, module] : *asDict(modules)) {
                if (TRY(defines(candidate, module)))
                    return candidate;
            }
        } else {
            FOR_EACH(candidate, modules) {
                if (TRY(defines(candidate, TRY(getItem(modules, candidate)))))
                    return candidate;
            }
        }
        moduleName = ID(__main__);
    }
    JSValue module = importModule(moduleName);
    if (!module)
        return errorMatches(ty().ImportError) || errorMatches(ty().ValueError) ? replaceError(picklingError(), "Can't pickle %R: %S", global, currentError()) : Failure();
    Maybe actual = follow(module, path, true);
    if (!actual)
        return errorMatches(ty().AttributeError) ? replaceError(picklingError(), "Can't pickle %R: it's not found as %S.%S", global, moduleName, name) : Failure();
    return isSameObject(properType(*actual), properType(global)) ? moduleName : raise(picklingError(), "Can't pickle %R: it's not the same object as %S.%S", global, moduleName, name);
}
static Values itemsOf(ValueArray* array) { return array ? Values { array->data(), static_cast<size_t>(array->size) } : Values { }; }
static void replaceArray(JSCell* owner, auto& field, ValueArray* replacement)
{
    didAdd(owner, itemsOf(replacement));
    willRemove(owner, itemsOf(field));
    field = replacement;
}
static ValueArray* resized(ValueArray* array, ssize size)
{
    ValueArray* result = TRY(ValueArray::create(size));
    copyValues(result->data(), itemsOf(array));
    vm().writeBarrier(result);
    return result;
}

struct PyPickler : PyObject {
    PY_CELL(PyPickler, PyObject)
    PY_FIELDS(Unowned<PyBytes*>, output, JSValue, write, JSValue, persistentID, JSValue, persistentIDAttribute, JSValue, dispatchTable, PyDict*, fastMemo, JSValue, reducerOverride, JSValue, bufferCallback,
        ValueArray*, memo /* A hash table of objects, each followed by its number. */)
    void visitMoreReferences(ReferenceVisitor& visitor)
    {
        for (ssize i = memo ? memo->size : 0; i;)
            visitor(memo->data()[i -= 2]);
    }

    bool initialize(JSValue file, JSValue givenProtocol, bool shouldFixImports, JSValue callback)
    {
        PoolScope poolScope;
        int64_t number = isNone(givenProtocol) ? -1 : TRY(toInt64(givenProtocol));
        if (number > highestProtocol)
            return valueError("pickle protocol must be <= %d", highestProtocol);
        isBinary = (protocol = number < 0 ? highestProtocol : number) > 0;
        fixesImports = shouldFixImports && protocol < 3;
        if (file && !(write = TRY(getOptionalAttr(file, ID(write)))))
            return typeError("file must have a 'write' attribute");
        if (!isNone(callback) && protocol < 5)
            return valueError("buffer_callback needs protocol >= 5");
        bufferCallback = unlessNone(callback);
        memo = memo ?: ValueArray::create(16);
        isFast = fastNesting = 0;
        capacity = 4096;
        return clearBuffer();
    }

    static JSValue* find(ValueArray* table, JSValue key)
    {
        size_t mask = table->size - 2;
        for (size_t i = (JSValue::encode(key) * hashMultiplier >> 32) & mask;; i = (i + 2) & mask) {
            if (JSValue* entry = table->data() + i; !*entry || *entry == key)
                return entry;
        }
    }
    bool isMemoized(JSValue object) { return !!*find(memo, object); }
    bool setInMemo(JSValue object, JSValue number)
    {
        JSValue* entry = find(memo, object);
        memo->set(entry - memo->data() + 1, number);
        if (*entry)
            return true;
        memo->set(entry - memo->data(), object);
        didReplace(this, { }, object);
        if (++memoCount * 3 < memo->size)
            return true;
        ValueArray* larger = TRY(ValueArray::create(std::bit_ceil<size_t>((memoCount > 50000 ? 4 : 8) * memoCount)));
        for (ssize i = 0; i < memo->size; i += 2) {
            if (entry = memo->data() + i; *entry)
                std::copy_n(entry, 2, find(larger, *entry));
        }
        Py::vm().writeBarrier(larger);
        memo = larger;
        return true;
    }
    JSValue clearMemo()
    {
        replaceArray(this, memo, memo ? TRY(ValueArray::create(memo->size)) : nullptr);
        memoCount = 0;
        return None;
    }

    bool clearBuffer()
    {
        length = 0;
        frameStart = -1;
        return !!(output = newBytes(capacity));
    }
    void commitFrame()
    {
        if (!isFraming || frameStart < 0)
            return;
        uint8_t* header = output->data() + frameStart;
        if (uint64_t size = length - std::exchange(frameStart, -1) - frameHeaderSize; size >= 4)
            *header = FRAME, memcpy(header + 1, &size, 8);
        else
            memmove(header, header + frameHeaderSize, size), length -= frameHeaderSize;
    }
    PyBytes* takeOutput() { return commitFrame(), output.take()->shrink(length); }
    bool flush() { PoolScope poolScope; return !!call(write, TRY(takeOutput())); }
    ALWAYS_INLINE uint8_t* extend(ssize count)
    {
        if ((isFraming && frameStart < 0) || count + 8 > capacity - length) [[unlikely]]
            TRY(makeRoom(count + 8));
        return output->data() + std::exchange(length, length + count);
    }
    bool makeRoom(ssize count)
    {
        if (ssize required = length + count + frameHeaderSize; required > capacity) {
            PyBytes* larger = TRY(newBytes(required / 2 * 3));
            memcpy(larger->data(), output->data(), length);
            capacity = (output = larger)->size();
        }
        if (isFraming && frameStart < 0)
            frameStart = std::exchange(length, length + frameHeaderSize);
        return true;
    }
    ALWAYS_INLINE bool emit(uint8_t opcode, uint64_t argument = 0, int size = 0)
    {
        uint8_t* data = TRY(extend(1 + size));
        *data = opcode;
        memcpy(data + 1, &argument, 8);
        return true;
    }
    bool emit(Bytes data) { return memcpy(TRY(extend(data.size())), data.data(), data.size()); }
    bool emitLine(uint8_t opcode, std::string_view text, const char* end = "\n") { return emit(opcode) && emit(bytesOf(text)) && emit(bytesOf(end)); }
    bool emitData(uint8_t opcode, int sizeOfLength, Bytes data, JSValue payload)
    {
        if (std::ssize(data) < frameSizeTarget)
            return emit(opcode, data.size(), sizeOfLength) && emit(data);
        commitFrame();
        SetForScope notFraming(isFraming, false);
        return emit(opcode, data.size(), sizeOfLength) && (write ? flush() && call(write, payload ?: TRY(newBytes(data))) && clearBuffer() : emit(data));
    }
    bool emitNumber(int64_t number, PickleOpcode text, PickleOpcode small, PickleOpcode large)
    {
        if (!isBinary)
            return emitLine(text, std::to_string(number));
        return number < 256 ? emit(small, number, 1) : number <= UINT32_MAX ? emit(large, number, 4) : raise(picklingError(), "memo id too large for LONG_BIN%s", text == GET ? "GET" : "PUT");
    }
    bool emitGet(JSValue object) { return emitNumber(clampToInt64(find(memo, object)[1]), GET, BINGET, LONG_BINGET); }
    bool memoize(JSValue object)
    {
        ssize number = memoCount;
        return isFast || (setInMemo(object, pyInt(number)) && (protocol >= 4 ? emit(MEMOIZE) : emitNumber(number, PUT, BINPUT, LONG_BINPUT)));
    }

    bool saveInt(JSValue value)
    {
        if (int32_t small; value.isInt32())
            return small = value.asInt32(), !isBinary ? emitLine(INT, std::to_string(small)) : small >> 16 ? emit(BININT, small, 4) : small >> 8 ? emit(BININT2, small, 2) : emit(BININT1, small, 1);
        if (protocol < 2)
            return emitLine(LONG, asciiView(TRY(repr(value))), "L\n");
        Vector<uint8_t, 16> data(bitLength(value) / 8 + 1);
        TRY((data.size() <= INT32_MAX || overflowError("int too large to pickle")) && intToByteArray(value, data.mutableSpan(), true, true));
        if (data.last() == 0xff && (data[data.size() - 2] & 0x80))
            data.removeLast();
        return (data.size() < 256 ? emit(LONG1, data.size(), 1) : emit(LONG4, data.size(), 4)) && emit(data.span());
    }
    bool saveData(JSValue object, Bytes data, bool isReadOnly)
    {
        if (data.size() > UINT32_MAX && protocol < 4)
            return overflowError("serializing a bytes object larger than 4 GiB requires pickle protocol 4 or higher");
        auto [opcode, size] = !isReadOnly ? std::pair { BYTEARRAY8, 8 } : data.size() < 256 ? std::pair { SHORT_BINBYTES, 1 } : data.size() <= UINT32_MAX ? std::pair { BINBYTES, 4 } : std::pair { BINBYTES8, 8 };
        return emitData(opcode, size, data, object) && memoize(object);
    }
    bool saveBuffer(JSValue object)
    {
        Buffer view;
        TRY((protocol >= 5 || raise(picklingError(), "PickleBuffer can only be pickled with protocol >= 5")) && view.acquire(object, PyBUF_FULL_RO));
        if (view.suboffsets || !view.isContiguous('A'))
            return raise(picklingError(), "PickleBuffer can not be pickled when pointing to a non-contiguous buffer");
        return !bufferCallback || TRY(isTrue(call(bufferCallback, object))) ? saveData(object, view.span(), view.readOnly) : emit(NEXT_BUFFER) && (!view.readOnly || emit(READONLY_BUFFER));
    }
    bool saveStr(JSString* string)
    {
        if (!isBinary) {
            StrBuilder escaped;
            for (char32_t c : Str(string))
                c >= 256 || c == '\\' || !c || c == '\n' || c == '\r' || c == 0x1a ? void(escaped.appendFormat(c >> 16 ? "\\U%08x" : "\\u%04x", c)) : escaped.append(c);
            return emitLine(UNICODE, asciiView(TRY(escaped.finish()))) && memoize(string);
        }
        PyBytes* encoded = string->is8Bit() && isASCII(string) ? nullptr : TRY(encodeUTF8(string, "surrogatepass"));
        Bytes data = encoded ? encoded->span() : bytesOf(asciiView(string));
        if (data.size() > UINT32_MAX && protocol < 4)
            return overflowError("serializing a string larger than 4 GiB requires pickle protocol 4 or higher");
        auto [opcode, size] = data.size() < 256 && protocol >= 4 ? std::pair { SHORT_BINUNICODE, 1 } : data.size() <= UINT32_MAX ? std::pair { BINUNICODE, 4 } : std::pair { BINUNICODE8, 8 };
        return emitData(opcode, size, data, encoded) && memoize(string);
    }
    bool savePart(JSValue part, JSValue object, const char* what) { return save(part) || noteError("when serializing %T %s", object, what); }
    bool saveItem(JSValue item, JSValue object, ssize index) { return save(item) || noteError("when serializing %T item %zd", object, index); }
    bool saveEntry(JSValue key, JSValue value, JSValue object) { return save(key) && (save(value) || noteError("when serializing %T item %R", object, key)); }
    bool saveTuple(PyTuple* tuple)
    {
        if (!tuple->size())
            return protocol ? emit(EMPTY_TUPLE) : emit(MARK, TUPLE, 1);
        bool isShort = tuple->size() <= 3 && protocol >= 2;
        TRY(isShort || emit(MARK));
        for (ssize i = 0; i < tuple->size(); ++i)
            TRY(saveItem(tuple->at(i), tuple, i));
        if (!isMemoized(tuple))
            return emit(isShort ? TUPLE1 + tuple->size() - 1 : TUPLE) && memoize(tuple);
        return (!isShort && isBinary ? emit(POP_MARK) : emit(bytesOf(std::string(tuple->size() + !isShort, POP)))) && emitGet(tuple);
    }
    bool saveIterated(JSValue iterator, JSValue object, bool arePairs)
    {
        PoolScope poolScope;
        ssize total = 0;
        auto check = [&](JSValue item) { return !arePairs || (isTuple(item) && asTuple(item)->size() == 2) || typeError("dict items iterator must return 2-tuples"); };
        auto saveOne = [&](JSValue item) { return arePairs ? saveEntry(asTuple(item)->at(0), asTuple(item)->at(1), object) : saveItem(item, object, total++); };
        for (PoolMark mark; JSValue first = TRY(next(iterator)); mark.finish()) {
            TRY(check(first));
            JSValue item = protocol ? TRY(next(iterator)) : JSValue();
            TRY((!item || emit(MARK)) && saveOne(first));
            ssize count = 1;
            for (; item; mark.finish(), item = ++count == batchSize ? JSValue() : TRY(next(iterator)))
                TRY(check(item) && saveOne(item));
            TRY(emit(count > 1 ? (arePairs ? SETITEMS : APPENDS) : arePairs ? SETITEM : APPEND));
            if (protocol && count < batchSize)
                break;
        }
        return true;
    }
    // `saveNext` tells whether there was anything left.
    bool saveInBatches(const char* what, uint8_t one, uint8_t many, const auto& size, const auto& saveNext)
    {
        for (ssize total = 0, expected = size(); total < expected;) {
            if (one && expected - total == 1)
                return saveNext() && emit(one);
            TRY(emit(MARK));
            ssize first = total;
            for (PoolMark mark; total - first < batchSize && TRY(saveNext()); mark.finish())
                ++total;
            TRY(emit(many) && ((size() == expected && total > first) || runtimeError("%s changed size during iteration", what)));
        }
        return true;
    }
    bool saveList(PyList* list, JSValue original = { })
    {
        ssize i = -1;
        TRY((isBinary ? emit(EMPTY_LIST) : emit(MARK, LIST, 1)) && memoize(original ? identityOf(original) : list));
        if (!protocol)
            return !list->size() || saveIterated(iter(list), list, false);
        return saveInBatches("list", APPEND, APPENDS, [&] { return list->size(); }, [&]() -> Truth { return ++i < list->size() && TRY(saveItem(noted(list->at(i)), list, i)); });
    }
    bool saveDict(PyDict* dict)
    {
        auto entries = dict->begin();
        TRY((isBinary ? emit(EMPTY_DICT) : emit(MARK, DICT, 1)) && memoize(identityOf(dict)));
        if (!protocol)
            return !dict->size() || saveIterated(TRY(iter(callMethod(dict, ID(items)))), dict, true);
        return saveInBatches("dictionary", SETITEM, SETITEMS, [&] { return dict->size(); }, [&]() -> Truth { return entries != nullptr && TRY(saveEntry(entries.entry.key, entries.entry.value, dict)); });
    }
    bool saveSet(PySet* set, bool isFrozen)
    {
        if (protocol < 4)
            return saveCall(set, typeOf(set), tupleOf(TRY(toList(set))));
        SetEntry entry;
        ssize position = 0;
        auto saveNext = [&]() -> Truth { return set->next(position, entry) && TRY(savePart(noted(entry.key), set, "element")); };
        if (!isFrozen)
            return emit(EMPTY_SET) && memoize(identityOf(set)) && saveInBatches("set", 0, ADDITEMS, [&] { return set->size(); }, saveNext);
        for (TRY(emit(MARK)); TRY(saveNext());) { }
        return isMemoized(set) ? emit(POP_MARK) && emitGet(set) : emit(FROZENSET) && memoize(set);
    }
    bool guarded(JSValue object, const auto& function)
    {
        if (isFast && ++fastNesting >= fastNestingLimit) {
            if ((fastMemo = fastMemo ?: newDict())->contains(idOf(object)) == true)
                return fastNesting = -1, valueError("fast mode: can't pickle cyclic objects including object type %.200s at %p", object, object);
            fastMemo->set(idOf(object), None);
        }
        bool result = function();
        return (!isFast || fastNesting-- < fastNestingLimit || fastMemo->remove(idOf(object))) && result;
    }
    bool saveGlobal(JSValue object, JSValue name = { })
    {
        name = name ?: TRY(getOptionalAttr(object, ID(__qualname__))) ?: TRY(getAttr(object, ID(__name__)));
        PyList* path = TRY(dottedPath(name));
        for (ssize i = path->size() - 1; i > 0; --i) {
            if (JSString* mangled = mangle(asStr(path->at(i - 1)), asStr(path->at(i))); path->at(i) != mangled)
                path->set(i, mangled), name = join(STR("."), path);
        }
        JSValue module = TRY(moduleNameOf(object, name, path));
        if (JSValue found = protocol >= 2 ? TRY(asDict(stateAt(ExtensionRegistry))->find(tupleOf(module, name))) : JSValue()) {
            int64_t code = TRY(toInt64(found));
            return code <= 0 || code > INT32_MAX ? runtimeError("extension code %ld is out of range", code) : code >> 16 ? emit(EXT4, code, 4) : code >> 8 ? emit(EXT2, code, 2) : emit(EXT1, code, 1);
        }
        if (protocol >= 4)
            return save(module) && save(name) && emit(STACK_GLOBAL) && memoize(identityOf(object));
        for (ssize i = 1; i < path->size(); ++i)
            TRY((name = path->at(0)) && save(stateAt(GetAttr)) && (protocol >= 2 || emit(MARK)));
        TRY_KEEPING(emit(GLOBAL) && (!fixesImports || mapNames(ReverseNameMapping, module, name)));
        for (auto [text, what] : { std::pair { module, "module" }, { name, "global" } }) {
            PyBytes* encoded = !isStr(text) ? typeError("bad argument type for built-in operation") : (protocol == 3 ? encodeUTF8 : encodeASCII)(text, nullptr);
            if (!encoded)
                return errorMatches(ty().UnicodeEncodeError) && replaceError(picklingError(), "can't pickle %s identifier %R using pickle protocol %i", what, text, protocol);
            TRY(emit(encoded->span()) && emit('\n'));
        }
        for (ssize i = 1; i < path->size(); ++i)
            TRY(save(path->at(i)) && emit(protocol < 2 ? TUPLE : TUPLE2, REDUCE, 1));
        return memoize(identityOf(object));
    }
    bool saveCall(JSValue object, JSValue callable, PyTuple* arguments) { return saveReduced(tupleOf(callable, arguments), object); }
    bool saveReduced(PyTuple* reduced, JSValue object)
    {
        if (reduced->size() < 2 || reduced->size() > 6)
            return raise(picklingError(), "tuple returned by __reduce__ must contain 2 through 6 elements");
        Args items = reduced->span();
        JSValue callable = items[0], state = unlessNone(items.get(2)), listItems = unlessNone(items.get(3)), dictItems = unlessNone(items.get(4)), setter = unlessNone(items.get(5));
        auto require = [](JSValue value, bool (*test)(JSValue), const char* which, const char* of, const char* what) { return !value || test(value) || raise(picklingError(), "%s %s must be %s, not %T", which, of, what, value); };
        constexpr const char* item = "item of the tuple returned by __reduce__";
        TRY(require(callable, Py::isCallable, "first", item, "callable") && require(items[1], isTuple, "second", item, "a tuple") && require(listItems, isIterator, "fourth", item, "an iterator")
            && require(dictItems, isIterator, "fifth", item, "an iterator") && require(setter, Py::isCallable, "sixth", item, "callable"));
        PyTuple* arguments = asTuple(items[1]);
        JSValue name = protocol >= 2 ? TRY(getOptionalAttr(callable, ID(__name__))) : JSValue();
        name = afterUsing(name, name && isStr(name) ? asStr(name) : emptyStr());
        if (constexpr const char* of = "argument to __newobj_ex__()"; equalStrings(asStr(name), ID(__newobj_ex__))) {
            if (arguments->size() != 3)
                return raise(picklingError(), "__newobj_ex__ expected 3 arguments, got %zd", arguments->size());
            JSValue type = arguments->at(0), positional = arguments->at(1), keywords = arguments->at(2);
            TRY(require(type, isType, "first", of, "a class") && require(positional, isTuple, "second", of, "a tuple") && require(keywords, isDict, "third", of, "a dict"));
            if (protocol >= 4)
                TRY(savePart(type, object, "class") && savePart(positional, object, "__new__ arguments") && savePart(keywords, object, "__new__ arguments") && emit(NEWOBJ_EX));
            else {
                PyList* all = TRY(listOf(TRY(getAttr(type, ID(__new__))), type));
                all->extend(asTuple(positional)->span());
                TRY(savePart(TRY(afterUsing(all, apply(stateAt(Partial), all->span(), asDict(keywords)))), object, "reconstructor") && savePart(emptyTuple(), object, "reconstructor") && emit(REDUCE));
            }
        } else if (equalStrings(asStr(name), ID(__newobj__))) {
            if (!arguments->size())
                return raise(picklingError(), "__newobj__ expected at least 1 argument, got 0");
            TRY(require(arguments->at(0), isType, "first", "argument to __newobj__()", "a class"));
            if (Held type = OWN(TRY(getOptionalAttr(object, ID(__class__))) ?: typeOf(object)); type != arguments->at(0))
                return raise(picklingError(), "first argument to __newobj__() must be %R, not %R", type, arguments->at(0));
            TRY(savePart(arguments->at(0), object, "class") && savePart(arguments->slice(1, arguments->size()), object, "__new__ arguments") && emit(NEWOBJ));
        } else
            TRY(savePart(callable, object, "reconstructor") && savePart(arguments, object, "reconstructor arguments") && emit(REDUCE));
        if (isMemoized(identityOf(object)))
            return emit(POP) && emitGet(identityOf(object));
        TRY(memoize(identityOf(object)) && (!listItems || saveIterated(listItems, object, false)) && (!dictItems || saveIterated(dictItems, object, true)));
        if (settle(); !state || !setter)
            return !state || (savePart(state, object, "state") && emit(BUILD));
        return savePart(setter, object, "state setter") && save(object) && savePart(state, object, "state") && emit(TUPLE2, REDUCE | POP << 8, 2);
    }
    // What object.__reduce_ex__() amounts to, without making the __dict__ that would slow the instance down.
    bool isPlainInstance(JSValue object, PyType* type)
    {
        TRY(isHidden && protocol >= 2 && hasJSType(object, PyInstanceType) && !hasMaterializedDict(asObject(object)) && type->tp_getattro == genericGetAttr && type->has(ManagedDict) && type->basicSize == 16 && type->tp_new);
        for (JSString* name : { ID(__reduce_ex__), ID(__reduce__), ID(__getstate__), ID(__class__), ID(__getnewargs_ex__), ID(__getnewargs__) })
            TRY(type->lookup(name) == ty().object->lookup(name) && !*instanceAttr(asObject(object), name));
        JSValue slotNames = type->dict()->get(ID(__slotnames__));
        return typeOf(type) == ty().type && slotNames && isList(slotNames) && !asList(slotNames)->size();
    }
    bool savePlainInstance(JSObject* object, PyType* type)
    {
        bool isEmpty = isInstanceDictEmpty(object);
        TRY(savePart(type, object, "class") && save(emptyTuple()) && emit(NEWOBJ) && memoize(object));
        if (isEmpty || hasMaterializedDict(object))
            return isEmpty || (savePart(instanceDict(object), object, "state") && emit(BUILD));
        Structure* structure = object->structure();
        Vector<std::pair<UniquedStringImpl*, PropertyOffset>, 16> attributes;
        structure->forEachProperty(Py::vm(), [&](auto& entry) { return entry.attributes() || entry.key()->isSymbol() || (attributes.append({ entry.key(), entry.offset() }), true); });
        auto isUnchanged = [&] { return object->structure() == structure && !structure->isDictionary(); };
        ssize position = 0;
        PyDict* standIn = newDict();
        TRY(save(standIn));
        return (saveInBatches("dictionary", SETITEM, SETITEMS, [&] { return isUnchanged() ? std::ssize(attributes) : instanceDict(object)->size(); }, [&]() -> Truth {
            if (DictEntry entry; !isUnchanged())
                return instanceDict(object)->next(position, entry) && TRY(entry.hold() && saveEntry(entry.key, entry.value, standIn));
            if (position == std::ssize(attributes))
                return false;
            auto [key, offset] = attributes[position++];
            return TRY(saveEntry(intern(static_cast<AtomStringImpl*>(key)), noted(object->getDirect(offset)), standIn));
        }) || noteError("when serializing %T state", object)) && emit(BUILD);
    }
    Truth savePersistent(JSValue object)
    {
        JSValue id = TRY(call(persistentID, object));
        if (isNone(id) || isBinary)
            return !isNone(id) && TRY(save(id, true) && emit(BINPERSID));
        JSString* text = TRY(str(id));
        return TRY(isASCII(text) ? emitLine(PERSID, utf8(text)->view()) : raise(picklingError(), "persistent IDs in protocol 0 must be ASCII strings"));
    }
    bool save(JSValue object, bool isPersistentID = false)
    {
        if (isFraming && frameStart >= 0 && length - frameStart - frameHeaderSize >= frameSizeTarget) [[unlikely]]
            TRY((commitFrame(), !write) || (flush() && clearBuffer()));
        if (persistentID && !isPersistentID && TRY(savePersistent(object)))
            return true;
        PyType* type = typeOf(object);
        if (type == ty().int_)
            return saveInt(object.isInt32() ? object : exactInt(object));
        if (type == ty().float_)
            return isBinary ? emit(BINFLOAT, std::byteswap(std::bit_cast<uint64_t>(floatValue(object))), 8) : emitLine(FLOAT, doubleToString(floatValue(object), 'r', 0, AddDotZero));
        if (!object.isCell())
            return isNone(object) ? emit(NONE) : protocol >= 2 ? emit(object.isTrue() ? NEWTRUE : NEWFALSE) : emitLine(INT, object.isTrue() ? "01" : "00");
        if (isMemoized(object))
            return emitGet(object);
        if (type == ty().str)
            return saveStr(asStr(object));
        PoolScope scope;
        if (auto* bytes = as<PyBytes>(object); type == ty().bytes)
            return protocol >= 3 ? saveData(bytes, bytes->span(), true) : bytes->size() ? saveCall(bytes, stateAt(Encode), tupleOf(TRY(decodeLatin1(bytes->span())), ID(latin1))) : saveCall(bytes, type, emptyTuple());
        TRY(checkStack(" while pickling an object"));
        if (JSValue target = identityOf(object); target != object && isMemoized(target))
            return emitGet(target);
        if (type == ty().tuple)
            return saveTuple(asTuple(object));
        if (type == rt().arrayLike)
            return guarded(object, [&] -> bool { return saveList(TRY(toList(object)), object); });
        if (type == ty().set && (as<PySet>(object)->isNative() || hash(TRY(toTuple(object))) || !TRY(swallow(ty().TypeError))))
            return saveSet(as<PySet>(object), false);
        if (type == ty().dict || type == ty().list || type == ty().frozenset)
            return guarded(object, [&] { return type == ty().dict ? saveDict(asDict(object)) : type == ty().list ? saveList(asList(object)) : saveSet(as<PySet>(object), true); });
        if (auto* bytes = as<PyByteArray>(object); isByteArray(object) && shown(type) == ty().bytearray)
            return protocol >= 5 ? saveData(bytes, bytes->span(), false) : saveCall(bytes, ty().bytearray, bytes->size() ? tupleOf(TRY(newBytes(bytes->span()))) : emptyTuple());
        if (type == TYPE(pickleBuffer))
            return saveBuffer(object);
        JSValue reduced = reducerOverride ? TRY(call(reducerOverride, object)) : NotImplemented;
        if (reduced == NotImplemented) {
            for (JSValue singleton : { None, ellipsis(), NotImplemented }) {
                if (object == typeOf(singleton))
                    return saveCall(object, type, tupleOf(singleton));
            }
            if (type == ty().type || shown(type) == ty().function)
                return saveGlobal(object);
            if (JSValue function = TRY(getOptionalItem(dispatchTable ?: stateAt(DispatchTable), shown(type))))
                reduced = call(function, object);
            else if (isType(object))
                return saveGlobal(object);
            else if (isPlainInstance(object, type))
                return savePlainInstance(asObject(object), type) || noteError("when serializing %T object", object);
            else if ((function = TRY(getOptionalAttr(object, ID(__reduce_ex__)))))
                reduced = call(function, pyInt(protocol));
            else
                reduced = (function = TRY(getOptionalAttr(object, ID(__reduce__)))) ? call(function) : raise(picklingError(), "Can't pickle %T object", object);
        }
        if (isStr(TRY(reduced)))
            return saveGlobal(object, reduced);
        return (isTuple(identityOf(reduced)) ? saveReduced(asTuple(identityOf(reduced)), object) : raise(picklingError(), "__reduce__ must return a string or tuple, not %T", reduced)) || noteError("when serializing %T object", object);
    }
    bool dump(JSValue object)
    {
        TRY(protocol < 2 || emit(PROTO, protocol, 1));
        SetForScope framing(isFraming, protocol >= 4);
        return save(object) && emit(STOP) && (commitFrame(), true);
    }

    ssize memoCount { 0 };
    ssize length { 0 };
    ssize capacity { 0 };
    ssize frameStart { -1 };
    int protocol { 0 };
    int isBinary { 0 };
    int isFast { 0 };
    int fastNesting { 0 };
    bool fixesImports { false };
    bool isFraming { false };
    bool isRunning { false };
    bool isHidden { false }; // Programs cannot get hold of it.
};
#define RUNNING(self, name) SetForScope isRunning(self->isRunning, TRY(!self->isRunning || runtimeError(name " object is already used")))

struct PyMemoProxy : PyObject {
    PY_CELL(PyMemoProxy, PyObject)
    PY_FIELDS(JSValue, owner)
    static JSValue create(PyType* type, JSValue owner)
    {
        auto* proxy = make<PyMemoProxy>(type);
        proxy->owner = owner;
        return proxy;
    }
};

PY_TYPE(PicklerMemoProxy, "_pickle.PicklerMemoProxy", PyMemoProxy, object)
USE_SLOT(PicklerMemoProxy, tp_hash, hashNotImplemented)
DEF(PicklerMemoProxy, clear)(PyMemoProxy* self) { return self->owner ? as<PyPickler>(self->owner)->clearMemo() : None; }
DEF(PicklerMemoProxy, copy)(PyMemoProxy* self)
{
    PyDict* result = newDict();
    for (Values rest = itemsOf(self->owner ? as<PyPickler>(self->owner)->memo.get() : nullptr); !rest.empty(); skip(rest, 2))
        TRY(!rest[0] || result->set(idOf(rest[0]), tupleOf(rest[1], rest[0])));
    return result;
}
DEF(PicklerMemoProxy, __reduce__)(PyMemoProxy* self) { return tupleOf(ty().dict, tupleOf(TRY(PicklerMemoProxy_copy(self)))); }

PY_TYPE(Pickler, "_pickle.Pickler", PyPickler, object)
INIT(Pickler)(PyPickler* self, JSValue file, JSValue protocol, bool fixesImports, JSValue callback)
{
    RUNNING(self, "Pickler");
    if (self->write) {
        replaceArray(self, self->memo, nullptr);
        self->forEachField(self, [](auto& field) { field.clear(); });
        self->memoCount = 0;
    }
    TRY(self->initialize(file, protocol, fixesImports, callback));
    self->dispatchTable = self->dispatchTable ?: TRY(getOptionalAttr(self, ID(dispatch_table)));
    return true;
}
MEMBER(Pickler, bin, isBinary, Writable)
MEMBER(Pickler, fast, isFast, Writable)
MEMBER(Pickler, dispatch_table, dispatchTable, MayBeUnset)
SLOT(Pickler, tp_getattro)(PyPickler* self, JSValue name) { return self->persistentIDAttribute && isStr(name) && equalStrings(asStr(name), ID(persistent_id)) ? self->persistentIDAttribute.get() : genericGetAttr(self, name); }
SLOT(Pickler, tp_setattro)(PyPickler* self, JSValue name, JSValue value) { return isStr(name) && equalStrings(asStr(name), ID(persistent_id)) ? self->persistentIDAttribute = value, true : genericSetAttr(self, name, value); }
DEF(Pickler, persistent_id)(JSValue, JSValue) { return None; }
DEF(Pickler, clear_memo)(PyPickler* self) { return self->clearMemo(); }
DEF(Pickler, __sizeof__)(PyPickler* self) { return pyInt(typeOf(self)->basicSize + (self->memo ? 32 + self->memo->size * 8 : 0) + (self->output ? *sizeOf(self->output) : 0)); }
DEF(Pickler, dump)(PyPickler* self, JSValue object)
{
    if (!self->write || !self->memo)
        return raise(picklingError(), "Pickler.__init__() was not called by %s.__init__()", self);
    RUNNING(self, "Pickler");
    {
        auto forgetHooks = makeScopeExit([&] { self->persistentID.clear(), self->reducerOverride.clear(); });
        PoolMark mark;
        JSValue hook = TRY(self->clearBuffer() ? getAttr(self, ID(persistent_id)) : JSValue());
        if (!isBuiltin(hook) || as<PyBuiltin>(hook)->self != self || as<PyBuiltin>(hook)->def->id != nativeID("_pickle.Pickler.persistent_id"))
            self->persistentID = hook;
        self->reducerOverride = isExactly(self, TYPE(Pickler)) ? JSValue() : TRY(getOptionalAttr(self, ID(reducer_override)));
        mark.reset();
        TRY(self->dump(object));
    }
    return noneIf(self->flush());
}
GETTER(Pickler, memo)(JSValue self) { return PyMemoProxy::create(TYPE(PicklerMemoProxy), self); }
SETTER(Pickler, memo)(PyPickler* self, JSValue value)
{
    if (!value)
        return typeError("attribute deletion is not supported");
    if (isExactly(value, TYPE(PicklerMemoProxy)))
        value = TRY(PicklerMemoProxy_copy(as<PyMemoProxy>(value)));
    if (!isDict(value))
        return typeError("'memo' attribute must be a PicklerMemoProxy object or dict, not %.200s", value);
    for (auto [key, pair] : *asDict(value))
        TRY(((isTuple(pair) && asTuple(pair)->size() == 2) || typeError("'memo' values must be 2-item tuples")) && intToSize(asTuple(pair)->at(0)));
    replaceArray(self, self->memo, ValueArray::create(16));
    self->memoCount = 0;
    for (auto [key, pair] : *asDict(value))
        TRY(self->setInMemo(asTuple(pair)->at(1), exactInt(asTuple(pair)->at(0))));
    return true;
}

static Failure truncated() { return raise(unpicklingError(), "pickle data was truncated"); }
static JSValue instantiate(JSValue type, PyTuple* arguments) { return !TRY(arguments)->size() && isType(type) && !TRY(hasAttr(type, ID(__getinitargs__))) ? callMethod(type, ID(__new__), type) : apply(type, Args(arguments->span())); }

struct PyUnpickler : PyObject {
    PY_CELL(PyUnpickler, PyObject)
    PY_FIELDS(JSValue, readLineOfFile, JSValue, readIntoOfFile, JSValue, readOfFile, JSValue, peekOfFile, ValueArray*, stack, JSValue, persistentLoad, JSValue, persistentLoadAttribute, JSValue, buffers, PyDict*, sparseMemo,
        ValueArray*, memo, ValueArray*, marks, Unowned<PyBytes*>, input, Unowned<PyBytes*>, encoding, Unowned<PyBytes*>, errors)
    void visitAllReferences(ReferenceVisitor& visitor)
    {
        visitor.properties(this), visitor(readLineOfFile, readIntoOfFile, readOfFile, peekOfFile);
        std::ranges::for_each(itemsOf(stack).first(height) | std::views::reverse, std::ref(visitor));
        visitor(persistentLoad, persistentLoadAttribute, buffers, sparseMemo);
        std::ranges::for_each(itemsOf(memo) | std::views::reverse, std::ref(visitor));
    }

    bool initialize(JSValue file, bool shouldFixImports, const CString& givenEncoding, const CString& givenErrors, JSValue givenBuffers)
    {
        if (PoolScope scope; file) {
            JSValue peek = TRY(getOptionalAttr(file, ID(peek))), readInto = TRY(getOptionalAttr(file, ID(readinto))), read = TRY(getOptionalAttr(file, ID(read))), readLine = TRY(getOptionalAttr(file, ID(readline)));
            if (!read || !readLine)
                return typeError("file must have 'read' and 'readline' attributes");
            peekOfFile = peek, readIntoOfFile = readInto, readOfFile = read, readLineOfFile = readLine;
        }
        encoding = newBytes(givenEncoding.view());
        errors = newBytes(givenErrors.view());
        buffers = unlessNone(givenBuffers) ? TRY(iter(givenBuffers)) : JSValue();
        fixesImports = shouldFixImports;
        stack = ValueArray::create(8);
        replaceArray(this, memo, ValueArray::create(32));
        protocol = 0;
        return true;
    }

    void setInput(Bytes bytes)
    {
        data = bytes.data();
        prefetched = end = bytes.size();
        position = 0;
        frameEnd = -1;
    }
    bool setInput(JSValue object)
    {
        Buffer buffer;
        TRY(object && (isExactBytes(object) || buffer.acquire(object, PyBUF_CONTIG_RO)));
        input = buffer ? TRY(newBytes(buffer.span())) : asBytesObject(object);
        return setInput(input->span()), true;
    }
    bool leaveFrame(bool isInside, const char* message = "pickle exhausted before end of frame")
    {
        TRY(!isInside || raise(unpicklingError(), message));
        end = endAfterFrame;
        frameEnd = -1;
        return true;
    }
    bool skipConsumed()
    {
        TRY(position <= prefetched || call(readOfFile, pyInt(position - prefetched)));
        prefetched = std::max(prefetched, position);
        return true;
    }
    bool readFileInto(PyBytes* target, ssize start)
    {
        ssize count = target->size() - start;
        if (!readIntoOfFile) {
            JSValue bytes = TRY(call(readOfFile, pyInt(count)));
            if (!isBytes(bytes))
                return valueError("read() returned non-bytes object (%R)", typeOf(bytes));
            return asBytesObject(bytes)->size() < count ? truncated() : !!memcpy(target->data() + start, asBytesObject(bytes)->data(), count);
        }
        ssize size = TRY(intToSize(TRY(call(readIntoOfFile, newMemoryView(target, target->data() + start, count, false)))));
        return size < 0 ? valueError("readinto() returned negative size") : size >= count || truncated();
    }
    // Does not trust the size before the data has arrived.
    PyBytes* grow(PyBytes* bytes, ssize size, const auto& fill)
    {
        while (bytes->size() < size) {
            PyBytes* smaller = std::exchange(bytes, TRY(newBytes(bytes->size() + std::min(bytes->size() ?: firstReadSize, size - bytes->size()))));
            memcpy(bytes->data(), smaller->data(), smaller->size());
            TRY(fill(bytes, smaller->size()));
        }
        return bytes;
    }
    bool readFile(ssize count)
    {
        TRY(skipConsumed());
        if (peekOfFile && count < prefetchSize) {
            if (Held peeked = OWN(call(peekOfFile, pyInt(prefetchSize)))) {
                TRY(setInput(peeked));
                if (prefetched = 0; count <= end)
                    return true;
            } else
                TRY(swallow(ty().NotImplementedError)), peekOfFile.clear();
        }
        TRY(setInput(call(readOfFile, pyInt(std::min(count, firstReadSize)))));
        return end < firstReadSize || setInput(grow(input, count, [&](PyBytes* target, ssize start) { return readFileInto(target, start); }));
    }
    ALWAYS_INLINE const uint8_t* read(ssize count) { return count <= end - position || makeAvailable(count) ? data + std::exchange(position, position + count) : nullptr; }
    bool makeAvailable(ssize count)
    {
        if (position > ssizeMax - count)
            return raise(unpicklingError(), "read would overflow (invalid bytecode)");
        if (frameEnd >= 0 && TRY(leaveFrame(position < frameEnd)) && count <= end - position)
            return true;
        return (readOfFile && TRY(readFile(count)) && count <= end) || truncated();
    }
    PyBytes* readBytes(ssize size)
    {
        if (size <= end - position)
            return newBytes(Bytes(read(size), size));
        return grow(emptyBytes(), size, [&](PyBytes* target, ssize start) -> bool {
            TRY(frameEnd < 0 || target->size() - start <= end - position || leaveFrame(position < end));
            ssize count = std::min(end - position, target->size() - start);
            memcpy(target->data() + start, read(count), count);
            return start + count == target->size() || (readOfFile ? skipConsumed() && readFileInto(target, start + count) : truncated());
        });
    }
    std::optional<int64_t> readNumber(int size, bool isSigned = false)
    {
        int64_t result = 0;
        memcpy(&result, TRY(read(size)), size);
        return isSigned ? static_cast<int32_t>(result) : result;
    }
    Size readSize(int size, const char* what, const char* message = "%s exceeds system's maximum size of %zd bytes")
    {
        int64_t result = TRY(readNumber(size));
        return result < 0 ? overflowError(message, what, ssizeMax) : Size(result);
    }
    std::optional<Bytes> readCounted(int size, const char* what)
    {
        int64_t count = TRY(readNumber(size, true));
        return count < 0 ? raise(unpicklingError(), "%s pickle has negative byte count", what) : std::optional(Bytes(TRY(read(count)), count));
    }
    // Without the newline that follows it.
    std::optional<Bytes> readLine(bool mayBeEmpty = false)
    {
        const void* found;
        while (!(found = memchr(data + position, '\n', end - position)) && frameEnd >= 0)
            TRY(leaveFrame(position < frameEnd));
        if (!found) {
            TRY((readOfFile || truncated()) && skipConsumed() && setInput(call(readLineOfFile)) && ((end && data[end - 1] == '\n') || truncated()));
            found = data + end - 1;
        }
        Bytes line(data + position, static_cast<const uint8_t*>(found));
        position += line.size() + 1;
        lineSize = line.size() + 2;
        return mayBeEmpty || !line.empty() ? std::optional(line) : truncated();
    }
    std::optional<std::string> readText()
    {
        Bytes line = TRY(readLine());
        return std::string(textOf({ line.data(), line.size() + 1 })).c_str();
    }

    ssize fence() { return markCount ? smallIntValue(marks->data()[markCount - 1]) : 0; }
    Failure underflow() { return raise(unpicklingError(), markCount ? "unexpected MARK found" : "unpickling stack underflow"); }
    Size popMark() { return markCount ? Size(smallIntValue(marks->data()[--markCount])) : raise(unpicklingError(), "could not find MARK"); }
    ALWAYS_INLINE bool push(JSValue value)
    {
        TRY(!!value);
        if (height == stack->size) [[unlikely]]
            stack = TRY(resized(stack, height * 2));
        stack->set(height++, value);
        didReplace(this, { }, value);
        return true;
    }
    Values above(ssize start) { return { stack->data() + start, stack->data() + height }; }
    bool dropTo(ssize start)
    {
        willRemove(this, above(start));
        std::fill(stack->data() + start, stack->data() + std::exchange(height, start), JSValue());
        return true;
    }
    JSValue top() { return height > fence() ? stack->data()[height - 1] : underflow(); }
    JSValue pop()
    {
        JSValue value = noted(TRY(top()));
        return dropTo(height - 1), value;
    }
    template<typename T> T* popAs(T* (*create)(Values), ssize start)
    {
        T* result = TRY(start < fence() ? underflow() : create(above(start)));
        return dropTo(start), result;
    }
    PyTuple* popTuple(ssize start) { return popAs<PyTuple>(newTuple, start); }
    JSValue below(ssize start) { return start > height || start <= fence() ? underflow() : stack->data()[start - 1]; }

    JSValue getFromMemo(ssize index)
    {
        bool isDense = isValidIndex(index, memo->size);
        if (isDense && memo->data()[index])
            return memo->data()[index];
        JSValue key = pyInt(static_cast<size_t>(index));
        JSValue value = !sparseMemo ? JSValue() : TRY(isDense ? sparseMemo->pop(key) : sparseMemo->find(key));
        if (isDense)
            memo->set(index, value), didReplace(this, { }, value);
        return value ?: raise(unpicklingError(), "Memo value not found at index %zd", index);
    }
    bool putInMemo(ssize index, JSValue value)
    {
        if (index >= std::ssize(itemsOf(memo))) {
            if (index > memoCount * 2)
                return (sparseMemo = sparseMemo ?: newDict())->set(pyInt(index), value);
            memo = TRY(resized(memo, index * 2 ?: 1));
        }
        JSValue old = memo->data()[index];
        memo->set(index, value);
        memoCount += !old;
        didReplace(this, old, value);
        return true;
    }

    JSValue findClass(JSValue module, JSValue name)
    {
        TRY_KEEPING(AUDIT("pickle.find_class", module, name) && (protocol >= 3 || !fixesImports || mapNames(NameMapping, module, name)));
        JSValue imported = TRY(importModule(module));
        if (protocol < 4)
            return getAttr(imported, name);
        PyList* path = TRY(dottedPath(name));
        Maybe result = follow(imported, path, true);
        return result ? *result : path->size() > 1 ? replaceError(ty().AttributeError, "Can't resolve path %R on module %R", name, module) : Failure();
    }
    JSValue classNamed(JSValue module, JSValue name) { return callMethod(this, ID(find_class), module, name); }
    JSValue readClass(const char* codec)
    {
        JSString* module = TRY(decode(TRY(readLine()), codec, nullptr));
        return classNamed(module, TRY(decode(TRY(readLine()), codec, nullptr)));
    }
    JSValue decodeString(Bytes bytes) { return !strcmp(encoding->chars(), "bytes") ? JSValue(newBytes(bytes)) : decode(bytes, encoding->chars(), errors->chars()); }
    JSValue loadExtension(int64_t code)
    {
        if (code <= 0)
            return raise(unpicklingError(), "EXT specifies code <= 0");
        if (JSValue cached = TRY(asDict(stateAt(ExtensionCache))->find(pyInt(code))))
            return cached;
        JSValue pair = TRY(asDict(stateAt(InvertedRegistry))->find(pyInt(code)));
        if (!pair || !isTuple(pair) || asTuple(pair)->size() != 2 || !std::ranges::all_of(*asTuple(pair), isStr))
            return valueError(pair ? "_inverted_registry[%ld] isn't a 2-tuple of strings" : "unregistered extension code %ld", code);
        JSValue result = TRY(classNamed(asTuple(pair)->at(0), asTuple(pair)->at(1)));
        return asDict(stateAt(ExtensionCache))->set(pyInt(code), result) ? result : JSValue();
    }
    JSValue loadNewObject(bool hasKeywords)
    {
        JSValue keywords = hasKeywords ? TRY(pop()) : JSValue(), arguments = TRY(pop()), type = TRY(pop());
        auto fail = [&](const char* message, JSValue value) { return raise(unpicklingError(), message, hasKeywords ? "NEWOBJ_EX" : "NEWOBJ", value); };
        if (!isType(type) || !asType(type)->tp_new)
            return fail(isType(type) ? "%s class argument '%.200s' doesn't have __new__" : "%s class argument must be a type, not %.200s", type);
        if (!isTuple(arguments))
            return fail("%s args argument must be a tuple, not %.200s", arguments);
        if (!keywords)
            return asType(type)->tp_new(asType(type), asTuple(arguments)->span());
        ArgsBuffer buffer;
        TRY_KEEPING(isDict(keywords) ? buffer.initialize(asTuple(arguments)->span(), asDict(keywords)) : fail("%s kwargs argument must be a dict, not %.200s", keywords));
        return asType(type)->tp_new(asType(type), buffer.args);
    }
    bool callForEach(JSValue function, ssize start)
    {
        for (ssize i = start, mark = pool.size; function && i < height; ++i, drainPool(mark)) {
            JSValue item = noted(std::exchange(stack->data()[i], JSValue()));
            didReplace(this, item, { });
            TRY_OR(break, !!call(function, item));
        }
        return dropTo(start) && !hasError();
    }
    bool append(ssize start)
    {
        JSValue list = TRY(below(start));
        if (isExactList(list))
            return asList(list)->extend(above(start)) && dropTo(start);
        JSValue extend = TRY(getOptionalAttr(list, ID(extend)));
        return extend ? !!call(extend, TRY(popAs<PyList>(newList, start))) : callForEach(getAttr(list, ID(append)), start);
    }
    bool setItems(JSValue dict, ssize start, const char* what)
    {
        TRY(dict && (!((height - start) % 2) || raise(unpicklingError(), "odd number of items for %s", what)));
        for (ssize i = start; i < height; i += 2)
            TRY_OR(break, isExactDict(dict) ? asDict(dict)->set(stack->data()[i], stack->data()[i + 1]) : setItem(dict, stack->data()[i], stack->data()[i + 1]));
        return dropTo(start) && !hasError();
    }
    bool build()
    {
        JSValue state = TRY(height - 2 < fence() ? underflow() : pop()), instance = top(), slotState;
        if (JSValue setState = TRY(getOptionalAttr(instance, ID(__setstate__))))
            return !!call(setState, state);
        if (isTuple(state) && asTuple(state)->size() == 2)
            std::tie(state, slotState) = std::pair { noted(asTuple(state)->at(0)), afterUsing(state, noted(asTuple(state)->at(1))) };
        if (!isNone(state)) {
            if (!isDict(state))
                return raise(unpicklingError(), "state is not a dictionary");
            JSValue descriptor = typeOf(instance)->lookup(ID(__dict__));
            bool isPlain = hasJSType(instance, PyInstanceType) && typeOf(instance)->tp_getattro == genericGetAttr && descriptor && isExactly(descriptor, ty().getset_descriptor)
                && !as<PyGetSetDescriptor>(descriptor)->def->closure && as<PyDescriptor>(descriptor)->name == ID(__dict__) && isInstanceOf(instance, as<PyDescriptor>(descriptor)->owner) && !hasMaterializedDict(asObject(instance));
            Held dict = OWN(isPlain ? JSValue() : TRY(getAttr(instance, ID(__dict__))));
            for (auto [key, value] : *asDict(state))
                TRY(isPlain ? setInstanceAttr(asObject(instance), key, value) : setItem(dict, isExactStr(key) ? intern(asStr(key)) : key, value));
        }
        if (!slotState || !isDict(slotState))
            return !slotState || raise(unpicklingError(), "slot state is not a dictionary");
        for (auto [key, value] : *asDict(slotState))
            TRY(setAttr(instance, key, value));
        return true;
    }
    bool step(uint8_t opcode)
    {
        switch (opcode) {
        case NONE: return push(None);
        case NEWTRUE: case NEWFALSE: return push(pyBool(opcode == NEWTRUE));
        case BININT: case BININT1: case BININT2: return push(pyInt(TRY(readNumber(opcode == BININT ? 4 : opcode == BININT1 ? 1 : 2, true))));
        case INT: {
            std::string text = TRY(readText());
            return push(text == "00\n" || text == "01\n" ? pyBool(text[1] == '1') : text.empty() ? pyInt(0) : intFromString(text, 10) ?: valueError("could not convert string to int"));
        }
        case LONG: {
            std::string text = TRY(readText());
            return push(intFromString(std::string_view(text).substr(0, text.size() - text.ends_with("L\n") * 2), 10));
        }
        case LONG1: case LONG4: return push(intFromByteArray(TRY(readCounted(opcode == LONG1 ? 1 : 4, "LONG")), true, true));
        case FLOAT: {
            std::string text = TRY(readText());
            size_t length;
            double value = parseDouble(text, length);
            if (!length)
                return valueError("could not convert string to float: '%.200s'", text);
            if (std::isinf(value) && !isASCIIAlpha(text[length - 1]))
                return overflowError("value too large to convert to float: '%.200s'", text);
            return push(text[length] && text[length] != '\n' ? valueError("could not convert string to float") : pyFloat(value));
        }
        case BINFLOAT: return push(pyFloat(unpackFloat(TRY(read(8)), 8, false)));
        case SHORT_BINBYTES: case BINBYTES: case BINBYTES8: return push(readBytes(TRY(readSize(opcode == BINBYTES ? 4 : opcode == BINBYTES8 ? 8 : 1, "BINBYTES"))));
        case BYTEARRAY8: {
            ssize size = TRY(readSize(8, "BYTEARRAY8"));
            return push(newByteArray(size <= end - position ? Bytes(read(size), size) : TRY(readBytes(size))->span()));
        }
        case NEXT_BUFFER:
            if (!buffers)
                return raise(unpicklingError(), "pickle stream refers to out-of-band data but no *buffers* argument was given");
            return push(TRY(next(buffers)) ?: raise(unpicklingError(), "not enough out-of-band buffers"));
        case READONLY_BUFFER: {
            JSValue view = TRY(newMemoryView(TRY(top())));
            return (getAttr(view, ID(readonly)).isTrue() || (pop() && push(callMethod(view, ID(toreadonly))))) && SUCCEEDS(callMethod(view, ID(release)));
        }
        case SHORT_BINSTRING: case BINSTRING: return push(decodeString(TRY(readCounted(opcode == BINSTRING ? 4 : 1, "BINSTRING"))));
        case STRING: {
            Bytes line = TRY(readLine(true));
            if (line.size() < 2 || line[0] != line.back() || (line[0] != '\'' && line[0] != '"'))
                return raise(unpicklingError(), "the STRING opcode argument must be quoted");
            return push(decodeString(TRY(decodeBytesEscape(line.subspan(1, line.size() - 2), nullptr))->span()));
        }
        case UNICODE: return push(decodeRawUnicodeEscape(TRY(readLine(true)), nullptr));
        case SHORT_BINUNICODE: case BINUNICODE: case BINUNICODE8: {
            ssize size = TRY(readSize(opcode == BINUNICODE ? 4 : opcode == BINUNICODE8 ? 8 : 1, "BINUNICODE"));
            return push(decodeUTF8(Bytes(TRY(read(size)), size), "surrogatepass"));
        }
        case EMPTY_TUPLE: return push(emptyTuple());
        case TUPLE1: case TUPLE2: case TUPLE3: return push(popTuple(height - (opcode - TUPLE1 + 1)));
        case TUPLE: return push(popTuple(TRY(popMark())));
        case EMPTY_LIST: return push(newList());
        case LIST: return push(popAs<PyList>(newList, TRY(popMark())));
        case EMPTY_DICT: return push(newDict());
        case DICT: {
            PyDict* dict = newDict();
            return setItems(dict, TRY(popMark()), "DICT") && push(dict);
        }
        case EMPTY_SET: return push(newSet());
        case ADDITEMS: {
            ssize mark = TRY(popMark());
            JSValue set = TRY(below(mark));
            return isSet(set) ? as<PySet>(set)->update(TRY(popTuple(mark))) : callForEach(getAttr(set, ID(add)), mark);
        }
        case FROZENSET: return push(newFrozenSet(TRY(popTuple(TRY(popMark())))));
        case OBJ: {
            ssize mark = TRY(popMark());
            PyTuple* arguments = TRY(height > mark ? popTuple(mark + 1) : underflow());
            return push(instantiate(TRY(pop()), arguments));
        }
        case INST: {
            ssize mark = TRY(popMark());
            JSValue type = TRY(readClass("ascii"));
            return push(instantiate(type, popTuple(mark)));
        }
        case NEWOBJ: case NEWOBJ_EX: return push(loadNewObject(opcode == NEWOBJ_EX));
        case GLOBAL: return push(readClass("utf-8"));
        case STACK_GLOBAL: {
            JSValue name = TRY(pop()), module = TRY(pop());
            return push(isExactStr(module) && isExactStr(name) ? classNamed(module, name) : raise(unpicklingError(), "STACK_GLOBAL requires str"));
        }
        case APPEND: return append(height - 1);
        case APPENDS: return append(TRY(popMark()));
        case SETITEM: return setItems(below(height - 2), height - 2, "SETITEMS");
        case SETITEMS: {
            ssize mark = TRY(popMark());
            return setItems(below(mark), mark, "SETITEMS");
        }
        case BUILD: return build();
        case DUP: return push(top());
        case BINGET: case LONG_BINGET: return push(getFromMemo(TRY(readNumber(opcode == BINGET ? 1 : 4))));
        case GET: return push(getFromMemo(TRY(intToSize(TRY(intFromString(TRY(readText()), 10))))));
        case BINPUT: case LONG_BINPUT: {
            ssize index = TRY(readNumber(opcode == BINPUT ? 1 : 4));
            return putInMemo(index, TRY(top()));
        }
        case PUT: {
            std::string text = TRY(readText());
            JSValue value = TRY(top());
            ssize index = TRY(intToSize(TRY(intFromString(text, 10))));
            return index < 0 ? valueError("negative PUT argument") : putInMemo(index, value);
        }
        case MEMOIZE: return putInMemo(memoCount, TRY(top()));
        case MARK:
            if (markCount == std::ssize(itemsOf(marks)))
                marks = TRY(resized(marks, markCount * 2 + 20));
            return !!(marks->data()[markCount++] = pyInt(height));
        case POP: return markCount && fence() == height ? !!popMark() : !!pop();
        case POP_MARK: return dropTo(TRY(popMark()));
        case PERSID: {
            JSString* id = decodeASCII(TRY(readLine(true)));
            return id ? push(loadPersistent(id)) : errorMatches(ty().UnicodeDecodeError) && raise(unpicklingError(), "persistent IDs in protocol 0 must be ASCII strings");
        }
        case BINPERSID: return push(loadPersistent(TRY(pop())));
        case REDUCE: {
            JSValue arguments = TRY(pop()), callable = TRY(pop());
            return push(isTuple(arguments) ? applyOnce(callable, Args(asTuple(arguments)->span())) : typeError("argument list must be a tuple"));
        }
        case PROTO: {
            int number = *TRY(read(1));
            return number <= highestProtocol ? protocol = number, true : valueError("unsupported pickle protocol: %d", number);
        }
        case FRAME: {
            ssize size = TRY(readNumber(8));
            TRY(frameEnd < 0 || leaveFrame(position < frameEnd, "beginning of a new frame before end of current frame"));
            TRY((size >= 0 || overflowError("FRAME length exceeds system's maximum of %zd bytes", ssizeMax)) && read(size));
            endAfterFrame = std::exchange(end, frameEnd = position);
            position -= size;
            return true;
        }
        case EXT1: case EXT2: case EXT4: return push(loadExtension(TRY(readNumber(1 << (opcode - EXT1), true))));
        default: return raise(unpicklingError(), isASCIIPrintable(opcode) && opcode != '\'' && opcode != '\\' ? "invalid load key, '%c'." : "invalid load key, '\\x%02x'.", opcode);
        }
    }
    JSValue loadPersistent(JSValue id) { return persistentLoad ? call(persistentLoad, id) : callMethod(this, ID(persistent_load), id); }
    JSValue load()
    {
        for (PoolMark mark;; mark.finish()) {
            uint8_t opcode = *TRY_OR(return errorMatches(unpicklingError()) ? raise(ty().EOFError, "Ran out of input") : Failure(), read(1));
            if (opcode == STOP)
                return skipConsumed() ? pop() : JSValue();
            TRY(step(opcode));
        }
    }

    const uint8_t* data { emptyBytes()->data() };
    ssize position { 0 };
    ssize end { 0 };
    ssize prefetched { 0 }; // What follows has only been peeked at.
    ssize frameEnd { -1 };
    ssize endAfterFrame { 0 };
    ssize height { 0 };
    ssize markCount { 0 };
    ssize memoCount { 0 };
    ssize lineSize { 0 };
    int protocol { 0 };
    bool fixesImports { false };
    bool isRunning { false };
};

PY_TYPE(UnpicklerMemoProxy, "_pickle.UnpicklerMemoProxy", PyMemoProxy, object)
USE_SLOT(UnpicklerMemoProxy, tp_hash, hashNotImplemented)
DEF(UnpicklerMemoProxy, clear)(PyMemoProxy* self)
{
    auto* unpickler = TRY_OR(return None, asOrNull<PyUnpickler>(self->owner));
    replaceArray(unpickler, unpickler->memo, TRY(ValueArray::create(itemsOf(unpickler->memo).size())));
    unpickler->sparseMemo.clear();
    unpickler->memoCount = 0;
    return None;
}
DEF(UnpicklerMemoProxy, copy)(PyMemoProxy* self)
{
    PyDict* result = newDict();
    for (ssize i = -1; JSValue value : itemsOf(self->owner ? as<PyUnpickler>(self->owner)->memo.get() : nullptr))
        TRY((++i, !value) || result->set(pyInt(i), value));
    return result;
}
DEF(UnpicklerMemoProxy, __reduce__)(PyMemoProxy* self) { return tupleOf(ty().dict, tupleOf(TRY(UnpicklerMemoProxy_copy(self)))); }

PY_TYPE(Unpickler, "_pickle.Unpickler", PyUnpickler, object)
INIT(Unpickler)(PyUnpickler* self, JSValue file, bool fixesImports, const CString& encoding, const CString& errors, JSValue buffers /* = { } */)
{
    RUNNING(self, "Unpickler");
    if (self->readOfFile) {
        self->stack && self->dropTo(0);
        replaceArray(self, self->memo, nullptr);
        self->forEachField(self, [](auto& field) { field.clear(); });
        self->setInput(emptyBytes()->span());
        self->lineSize = self->memoCount = 0;
    }
    return self->initialize(file, fixesImports, encoding, errors, buffers);
}
SLOT(Unpickler, tp_getattro)(PyUnpickler* self, JSValue name) { return self->persistentLoadAttribute && isStr(name) && equalStrings(asStr(name), ID(persistent_load)) ? self->persistentLoadAttribute.get() : genericGetAttr(self, name); }
SLOT(Unpickler, tp_setattro)(PyUnpickler* self, JSValue name, JSValue value) { return isStr(name) && equalStrings(asStr(name), ID(persistent_load)) ? self->persistentLoadAttribute = value, true : genericSetAttr(self, name, value); }
DEF(Unpickler, persistent_load)(JSValue, JSValue) { return raise(unpicklingError(), "A load persistent id instruction was encountered, but no persistent_load function was specified."); }
DEF(Unpickler, find_class)(PyUnpickler* self, JSValue module, JSValue name) { return self->findClass(module, name); }
DEF(Unpickler, __sizeof__)(PyUnpickler* self)
{
    return pyInt(typeOf(self)->basicSize + (itemsOf(self->memo).size() + itemsOf(self->marks).size()) * 8 + self->lineSize + (self->errors ? self->encoding->size() + self->errors->size() + 2 : 0));
}
DEF(Unpickler, load)(PyUnpickler* self)
{
    if (!self->stack)
        return raise(unpicklingError(), "Unpickler.__init__() was not called by %s.__init__()", self);
    RUNNING(self, "Unpickler");
    self->dropTo(self->markCount = self->protocol = 0);
    self->persistentLoad = OWN(TRY(getAttr(self, ID(persistent_load))));
    JSValue result = self->load();
    self->persistentLoad.clear();
    return result;
}
GETTER(Unpickler, memo)(JSValue self) { return PyMemoProxy::create(TYPE(UnpicklerMemoProxy), self); }
SETTER(Unpickler, memo)(PyUnpickler* self, JSValue value)
{
    if (!value)
        return typeError("attribute deletion is not supported");
    if (auto* other = isExactly(value, TYPE(UnpicklerMemoProxy)) ? asOrNull<PyUnpickler>(as<PyMemoProxy>(value)->owner) : nullptr)
        return replaceArray(self, self->memo, TRY(resized(other->memo, itemsOf(other->memo).size()))), true;
    if (!isDict(value))
        return typeError("'memo' attribute must be an UnpicklerMemoProxy object or dict, not %.200s", value);
    for (auto [key, item] : *asDict(value)) {
        ssize index = TRY(isInt(key) ? intToSize(key) : typeError("memo key must be integers"));
        TRY((index >= 0 || valueError("memo key must be positive integers.")) && self->putInMemo(index, item));
    }
    return replaceArray(self, self->memo, TRY(ValueArray::create(asDict(value)->size()))), true;
}

static PyPickler* pickle(JSValue object, JSValue file, JSValue protocol, bool fixesImports, JSValue callback)
{
    auto* pickler = make<PyPickler>(TYPE(Pickler));
    pickler->isHidden = true;
    return pickler->initialize(file, protocol, fixesImports, callback) && pickler->dump(object) ? pickler : nullptr;
}
DEF(pickles, dump)(JSValue object, JSValue file, JSValue protocol, bool fixesImports, JSValue callback) { return noneIf(TRY(pickle(object, file, protocol, fixesImports, callback))->flush()); }
DEF(pickles, dumps)(JSValue object, JSValue protocol, bool fixesImports, JSValue callback) { return TRY(pickle(object, { }, protocol, fixesImports, callback))->takeOutput(); }
DEF(pickles, load)(JSValue file, bool fixesImports, const CString& encoding, const CString& errors, JSValue buffers /* = { } */)
{
    auto* unpickler = make<PyUnpickler>(TYPE(Unpickler));
    return unpickler->initialize(file, fixesImports, encoding, errors, buffers) ? unpickler->load() : JSValue();
}
DEF(pickles, loads)(JSValue data, bool fixesImports, const CString& encoding, const CString& errors, JSValue buffers /* = { } */)
{
    Buffer buffer;
    auto* unpickler = make<PyUnpickler>(TYPE(Unpickler));
    TRY(buffer.acquire(data, PyBUF_CONTIG_RO) && unpickler->initialize({ }, fixesImports, encoding, errors, buffers));
    unpickler->setInput(buffer.length ? buffer.span() : emptyBytes()->span());
    return unpickler->load();
}

PY_MODULE(pickles, "_pickle")(PyModule* module)
{
    for (JSValue type : { JSValue(TYPE(pickleBuffer)), JSValue(TYPE(Pickler)), JSValue(TYPE(Unpickler)), pickleError(), picklingError(), unpicklingError() })
        TRY(module->add(asType(type)));
    PyList* state = newList();
    for (const char* name : { "dispatch_table", "_extension_registry", "_inverted_registry", "_extension_cache", "NAME_MAPPING", "IMPORT_MAPPING", "REVERSE_NAME_MAPPING", "REVERSE_IMPORT_MAPPING" }) {
        JSString* source = isASCIIUpper(*name) ? ID(_compat_pickle) : ID(copyreg);
        JSValue table = TRY(importAttr(source, intern(name)));
        TRY(isExactDict(table) ? state->append(table) : runtimeError("%U.%s should be a dict, not %.200s", source, name, table));
    }
    JSValue encode = TRY(importAttr(ID(codecs), ID(encode)));
    TRY(isCallable(encode) ? state->append(encode) : runtimeError("codecs.encode should be a callable, not %.200s", encode));
    TRY(state->append(TRY(importAttr(ID(functools), ID(partial)))) && state->append(TRY(builtin(ID(getattr)))));
    pickleState() = state->toTuple();
    return true;
}

#include "PyPickle.inc"

} // namespace JSC::Py
