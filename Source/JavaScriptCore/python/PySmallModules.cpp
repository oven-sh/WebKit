#include "config.h"
#include "PyCode.h"

#include <sys/stat.h>

namespace JSC::Py {

// _abc

struct PyABCData : PyObject {
    PY_CELL(PyABCData, PyObject)
    PY_FIELDS(PySet*, registry, PySet*, cache, PySet*, negativeCache)
    uint64_t negativeCacheVersion { rt().abcInvalidationCount };
};
PY_TYPE(abc_data, "_abc._abc_data", PyABCData, object)
static PyABCData* dataOf(JSValue cls)
{
    JSValue data = TRY(getAttr(cls, ID(_abc_impl)));
    return isExactly(data, TYPE(abc_data)) ? as<PyABCData>(data) : typeError("_abc_impl is set to a wrong type");
}
static Truth isIn(PySet* set, JSValue cls) { return set && set->size() && typeOf(cls)->weakListOffset ? set->contains(newWeakRef(cls)) : false; }
static constexpr MethodDef destroy { "_destroy", [](JSValue set, const Args& args) { return noneIf(!!as<PySet>(set)->discard(args[0])); }, MethodDef::Def, MethodDef::OneArgument };
bool forgetsClass(JSValue callback) { return isBuiltin(callback) && as<PyBuiltin>(callback)->def == &destroy; }
static bool addTo(auto& set, JSValue cls)
{
    if (!set)
        set = newSet();
    return set->add(TRY(newWeakRef(cls, newBuiltin(destroy, set))));
}
static JSValue clear(PySet* set)
{
    if (set)
        set->clear();
    return None;
}

PY_MODULE(abc, "_abc")(PyModule*) { return true; }
DEF(abc, get_cache_token)() { return pyInt(rt().abcInvalidationCount); }
DEF(abc, _reset_registry)(JSValue self) { return clear(TRY(dataOf(self))->registry); }
DEF(abc, _reset_caches)(JSValue self) { return clear(TRY(dataOf(self))->cache), clear(TRY(dataOf(self))->negativeCache); }
DEF(abc, _get_dump)(JSValue self)
{
    auto* data = TRY(dataOf(self));
    return tupleOf(newSet(data->registry), newSet(data->cache), newSet(data->negativeCache), pyInt(data->negativeCacheVersion));
}
DEF(abc, _abc_init)(JSValue self)
{
    PySet* abstracts = newFrozenSet();
    FOR_EACH(item, TRY(mappingItems(TRY(getAttr(self, ID(__dict__)))))) {
        PyTuple* pair = TRY(toTuple(item, "items() returned non-iterable"));
        TRY(pair->size() == 2 ? !TRY(isAbstract(pair->at(1))) || abstracts->add(pair->at(0)) : typeError("items() returned item which size is not 2"));
    }
    JSValue bases = TRY(getAttr(self, ID(__bases__)));
    for (JSValue base : tidily(*TRY(isTuple(bases) ? asTuple(bases) : typeError("__bases__ is not tuple")))) {
        FOR_EACH(name, TRY(getOptionalAttr(base, ID(__abstractmethods__))) ?: emptyTuple())
            TRY(!TRY(isAbstract(TRY(getOptionalAttr(self, name)))) || abstracts->add(name));
    }
    TRY(setAttr(self, ID(__abstractmethods__), abstracts) && setAttr(self, ID(_abc_impl), TYPE(abc_data)->allocate()));
    JSValue flags = TRY_OR(return None, isType(self) ? TRY(asType(self)->dict()->pop(ID(__abc_tpflags__))) : JSValue());
    asType(self)->modified(ID(__abc_tpflags__));
    unsigned long collectionFlags = isExactInt(flags) ? TRY(toInt64(flags)) & (Sequence | Mapping) : 0;
    return collectionFlags == (Sequence | Mapping) ? typeError("__abc_tpflags__ cannot be both Py_TPFLAGS_SEQUENCE and Py_TPFLAGS_MAPPING") : noneIf(asType(self)->flags |= collectionFlags);
}
static void updatePrototypes(PyType* type)
{
    type->modified(), type->jsPrototype ? updatePrototype(type) : void();
    for (PyType* subclass : type->liveSubclasses())
        vm().isSafeToRecurseSoft() ? updatePrototypes(subclass) : void();
}
bool addToRegistry(JSValue self, JSValue data, PyType* subclass)
{
    TRY(data && isExactly(data, TYPE(abc_data)) && addTo(as<PyABCData>(data)->registry, subclass));
    ++rt().abcInvalidationCount;
    if (isType(self) && asType(self)->has(Sequence | Mapping))
        subclass->setFlagsRecursively(Sequence | Mapping, asType(self)->flags & (Sequence | Mapping));
    for (JSValue base : isType(self) && !subclass->registeredAs ? asType(self)->order() : Values { }) {
        for (const char* name : { "collections.abc.KeysView", "collections.abc.ItemsView", "collections.abc.ValuesView", "collections.abc.Set", "numbers.Real" }) {
            if (!strcmp(asType(base)->shortName(), strrchr(name, '.') + 1) && equalStrings(TRY(asType(base)->fullyQualifiedName()), name))
                return subclass->registeredAs = name, updatePrototypes(subclass), true;
        }
    }
    return true;
}
DEF(abc, _abc_register)(JSValue self, JSValue subclass)
{
    if (!isType(subclass) || TRY(isSubclass(subclass, self)))
        return isType(subclass) ? subclass : typeError("Can only register classes");
    if (TRY(isSubclass(self, subclass)))
        return runtimeError("Refusing to create an inheritance cycle");
    return addToRegistry(self, TRY(dataOf(self)), asType(subclass)) ? subclass : JSValue();
}
DEF(abc, _abc_instancecheck)(JSValue self, JSValue instance)
{
    auto* data = TRY(dataOf(self));
    JSValue subclass = TRY(getOptionalAttr(instance, ID(__class__))) ?: typeOf(instance);
    if (TRY(isIn(data->cache, subclass)))
        return True;
    JSValue type = noted(typeOf(instance));
    bool isHonest = subclass == type;
    if (isHonest && data->negativeCacheVersion == rt().abcInvalidationCount && TRY(isIn(data->negativeCache, subclass)))
        return False;
    JSValue result = callMethod(self, ID(__subclasscheck__), subclass);
    return isHonest || TRY(isTrue(result)) ? result : callMethod(self, ID(__subclasscheck__), afterUsing(result, type));
}
DEF(abc, _abc_subclasscheck)(JSValue self, JSValue subclass)
{
    if (!isType(subclass))
        return typeError("issubclass() arg 1 must be a class");
    auto* data = TRY(dataOf(self));
    auto remember = [&](bool result) { return (result ? addTo(data->cache, subclass) : addTo(data->negativeCache, subclass)) ? pyBool(result) : JSValue(); };
    if (TRY(isIn(data->cache, subclass)))
        return True;
    if (std::exchange(data->negativeCacheVersion, rt().abcInvalidationCount) < rt().abcInvalidationCount)
        clear(data->negativeCache);
    if (TRY(isIn(data->negativeCache, subclass)))
        return False;
    if (JSValue verdict = TRY(callMethod(self, ID(__subclasshook__), subclass)); verdict != NotImplemented)
        return verdict.isBoolean() ? remember(verdict.isTrue()) : raise(ty().AssertionError, "__subclasshook__ must return either False, True, or NotImplemented");
    if (isType(self) && asType(subclass)->isSubtypeOf(asType(self)))
        return remember(true);
    if (TRY(isIn(data->registry, subclass)))
        return True;
    FOR_EACH(ref, newSet(data->registry)) {
        if (JSValue registered = weakRefTarget(ref); registered && TRY(isSubclass(subclass, registered)))
            return remember(true);
    }
    JSValue subclasses = TRY(callAttr(self, ID(__subclasses__)));
    TRY_KEEPING(givesList(subclasses) || typeError("__subclasses__() must return a list"));
    for (ssize i = 0; i < asList(subclasses)->size(); ++i) {
        if (TRY(isSubclass(subclass, noted(asList(subclasses)->at(i)))))
            return remember(true);
    }
    return remember(false);
}

// _types

PY_TYPE(capsule, "PyCapsule", PyCapsule, object)
SLOT(capsule, tp_repr)(PyCapsule* self) { return format(self->name ? "<capsule object \"%s\" at %p>" : "<capsule object NULL%s at %p>", self->name, self); }
JSValue newCapsule(void* pointer, const char* name, JSValue owner)
{
    auto* self = make<PyCapsule>(TYPE(capsule));
    self->pointer = pointer;
    self->name = name;
    self->owner = owner;
    return self;
}

extern TypeSpec FrameLocalsProxy_spec, SimpleNamespace_spec;
PY_MODULE(types, "_types")(PyModule* module)
{
    for (auto [name, type] : { std::pair { "AsyncGeneratorType", ty().async_generator }, { "BuiltinFunctionType", ty().builtin_function_or_method }, { "BuiltinMethodType", ty().builtin_function_or_method },
        { "CapsuleType", TYPE(capsule) }, { "CellType", ty().cell }, { "ClassMethodDescriptorType", ty().classmethod_descriptor }, { "CodeType", ty().code }, { "CoroutineType", ty().coroutine },
        { "EllipsisType", ty().ellipsis }, { "FrameType", ty().frame }, { "FrameLocalsProxyType", TYPE(FrameLocalsProxy) }, { "FunctionType", ty().function }, { "GeneratorType", ty().generator },
        { "GenericAlias", ty().GenericAlias }, { "GetSetDescriptorType", ty().getset_descriptor }, { "LambdaType", ty().function }, { "LazyImportType", ty().lazy_import }, { "MappingProxyType", ty().mappingproxy },
        { "MemberDescriptorType", ty().member_descriptor }, { "MethodDescriptorType", ty().method_descriptor }, { "MethodType", ty().method }, { "MethodWrapperType", ty().method_wrapper }, { "ModuleType", ty().module },
        { "NoneType", ty().NoneType }, { "NotImplementedType", ty().NotImplementedType }, { "SimpleNamespace", TYPE(SimpleNamespace) }, { "TracebackType", ty().traceback }, { "UnionType", ty().Union },
        { "WrapperDescriptorType", ty().wrapper_descriptor } })
        module->add(name, type);
    return true;
}

PY_MODULE(suggestions, "_suggestions")(PyModule*) { return true; }
DEF(suggestions, _generate_suggestions)(JSValue candidates, StrObject item)
{
    if (shownTypeOf(candidates) != ty().list || !givesList(candidates) || !std::ranges::all_of(asList(candidates)->span(), isStr))
        return typeError(isExactList(candidates) ? "all elements in 'candidates' must be strings" : "candidates must be a list");
    return calculateSuggestion(asList(candidates)->span(), item) ?: noneIf(!hasError());
}

PY_MODULE(sysconfig, "_sysconfig")(PyModule*) { return true; }
DEF(sysconfig, config_vars)()
{
    PyDict* result = newDict();
    return result->set(ID(Py_GIL_DISABLED), pyInt(0)) && result->set(ID(Py_DEBUG), pyInt(0)) ? result : nullptr;
}

// _stat

static std::optional<mode_t> toMode(JSValue value)
{
    uint64_t mode = TRY(toUInt64(isInt(value) ? value : TRY(toIndex(value))));
    return std::in_range<mode_t>(mode) ? std::optional<mode_t>(mode) : overflowError("mode out of range");
}
#ifndef S_IFWHT
constexpr int64_t S_IFWHT = 0, SF_SETTABLE = 0xffff0000;
#endif
PY_MODULE(stat, "_stat")(PyModule* module)
{
#if OS(DARWIN)
    ADD_CONSTANTS(module, SF_SUPPORTED, SF_SYNTHETIC);
#endif
    ADD_CONSTANTS(module, S_IFDIR, S_IFCHR, S_IFBLK, S_IFREG, S_IFIFO, S_IFLNK, S_IFSOCK, S_ISUID, S_ISGID, S_ISVTX, S_IRWXU, S_IRUSR, S_IWUSR, S_IXUSR, S_IRWXG, S_IRGRP, S_IWGRP, S_IXGRP, S_IRWXO, S_IROTH, S_IWOTH, S_IXOTH, SF_SETTABLE);
    return addConstants(module, "S_IFDOOR,S_IFPORT,S_IFWHT,S_ENFMT,S_IREAD,S_IWRITE,S_IEXEC,UF_SETTABLE,UF_NODUMP,UF_IMMUTABLE,UF_APPEND,UF_OPAQUE,UF_NOUNLINK,UF_COMPRESSED,UF_TRACKED,UF_DATAVAULT,UF_HIDDEN,SF_ARCHIVED,"
        "SF_IMMUTABLE,SF_APPEND,SF_NOUNLINK,SF_SNAPSHOT,SF_FIRMLINK,SF_DATALESS,ST_MODE,ST_INO,ST_DEV,ST_NLINK,ST_UID,ST_GID,ST_SIZE,ST_ATIME,ST_MTIME,ST_CTIME",
        { 0, 0, S_IFWHT, S_ISGID, S_IRUSR, S_IWUSR, S_IXUSR, 0xffff, 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0x8000, 0x10000, 0x20000, 0x40000, 0x100000, 0x200000, 0x800000, 0x40000000, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 });
}
DEF(stat, S_ISDIR)(JSValue mode) { return pyBool(S_ISDIR(TRY(toMode(mode)))); }
DEF(stat, S_ISCHR)(JSValue mode) { return pyBool(S_ISCHR(TRY(toMode(mode)))); }
DEF(stat, S_ISBLK)(JSValue mode) { return pyBool(S_ISBLK(TRY(toMode(mode)))); }
DEF(stat, S_ISREG)(JSValue mode) { return pyBool(S_ISREG(TRY(toMode(mode)))); }
DEF(stat, S_ISFIFO)(JSValue mode) { return pyBool(S_ISFIFO(TRY(toMode(mode)))); }
DEF(stat, S_ISLNK)(JSValue mode) { return pyBool(S_ISLNK(TRY(toMode(mode)))); }
DEF(stat, S_ISSOCK)(JSValue mode) { return pyBool(S_ISSOCK(TRY(toMode(mode)))); }
DEF(stat, S_ISDOOR)(JSValue mode) { return toMode(mode) ? False : JSValue(); }
ALIAS(stat, S_ISPORT, stat, S_ISDOOR)
DEF(stat, S_ISWHT)(JSValue mode) { return pyBool((TRY(toMode(mode)) & S_IFMT) == 0160000 && S_IFWHT); }
DEF(stat, S_IMODE)(JSValue mode) { return pyInt(TRY(toMode(mode)) & 07777); }
DEF(stat, S_IFMT)(JSValue mode) { return pyInt(TRY(toMode(mode)) & S_IFMT); }
DEF(stat, filemode)(JSValue value)
{
    mode_t mode = TRY(toMode(value));
    std::string text(1, (S_IFWHT ? "?pc?d?b?-?l?s?w?" : "?pc?d?b?-?l?s?\?\?")[mode >> 12 & 15]);
    for (int i = 0; i < 3; ++i)
        text += { "-r"[mode >> (8 - 3 * i) & 1], "-w"[mode >> (7 - 3 * i) & 1], (mode >> (11 - i) & 1 ? (i == 2 ? "Tt" : "Ss") : "-x")[mode >> (6 - 3 * i) & 1] };
    return newStr(text);
}

PY_MACROS(addErrorCodes, ENODEV, ENOCSI, EHOSTUNREACH, ENOMSG, EUCLEAN, EL2NSYNC, EL2HLT, ENODATA, ENOTBLK, ENOSYS, EPIPE, EINVAL, EOVERFLOW, EADV, EINTR, EUSERS, ENOTEMPTY, ENOBUFS, EPROTO, EREMOTE, ENAVAIL,
    ECHILD, ELOOP, EXDEV, E2BIG, ESRCH, EMSGSIZE, EAFNOSUPPORT, EBADR, EHOSTDOWN, EPFNOSUPPORT, ENOPROTOOPT, EBUSY, EWOULDBLOCK, EBADFD, EDOTDOT, EISCONN, ENOANO, ESHUTDOWN, ECHRNG, ELIBBAD, ENONET, EBADE,
    EBADF, EMULTIHOP, EIO, EUNATCH, EPROTOTYPE, ENOSPC, ENOEXEC, EALREADY, ENETDOWN, ENOTNAM, EACCES, ELNRNG, EILSEQ, ENOTDIR, ENOTUNIQ, EPERM, EDOM, EXFULL, ECONNREFUSED, EISDIR, EPROTONOSUPPORT, EROFS,
    EADDRNOTAVAIL, EIDRM, ECOMM, ESRMNT, EREMOTEIO, EL3RST, EBADMSG, ENFILE, ELIBMAX, ESPIPE, ENOLINK, ENETRESET, ETIMEDOUT, ENOENT, EEXIST, EDQUOT, ENOSTR, EBADSLT, EBADRQC, ELIBACC, EFAULT, EFBIG, EDEADLK,
    ENOTCONN, EDESTADDRREQ, ELIBSCN, ENOLCK, EISNAM, ECONNABORTED, ENETUNREACH, ESTALE, ENOSR, ENOMEM, ENOTSOCK, ESTRPIPE, EMLINK, ERANGE, ELIBEXEC, EL3HLT, ECONNRESET, EADDRINUSE, EOPNOTSUPP, EREMCHG, EAGAIN,
    ENAMETOOLONG, ENOTTY, ERESTART, ESOCKTNOSUPPORT, ETIME, EBFONT, EDEADLOCK, ETOOMANYREFS, EMFILE, ETXTBSY, EINPROGRESS, ENXIO, ENOPKG, ENOMEDIUM, EMEDIUMTYPE, ECANCELED, ENOKEY, EHWPOISON, EKEYEXPIRED,
    EKEYREVOKED, EKEYREJECTED, EOWNERDEAD, ENOTRECOVERABLE, ERFKILL, ENOTSUP, EAUTH, EBADARCH, EBADEXEC, EBADMACHO, EBADRPC, EDEVERR, EFTYPE, ENEEDAUTH, ENOATTR, ENOPOLICY, EPROCLIM, EPROCUNAVAIL,
    EPROGMISMATCH, EPROGUNAVAIL, EPWROFF, ERPCMISMATCH, ESHLIBVERS, EQFULL, ENOTCAPABLE)
JSValue errorNumberNamed(JSString* name) { return asDict(LAZY(addErrorCodes(newDict())))->get(name); }
PY_MODULE(errors, "errno")(PyModule* module)
{
    PyDict* names = newDict();
    for (auto [name, code] : *addErrorCodes(newDict()))
        names->set(code, name);
    return module->add("errorcode", names) && addErrorCodes(module->dict);
}

#include "PySmallModules.inc"

} // namespace JSC::Py
