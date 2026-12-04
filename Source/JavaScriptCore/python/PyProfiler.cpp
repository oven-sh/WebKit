#include "config.h"
#include "Py.h"

#include <map>

namespace JSC::Py {

struct PyProfiler : PyObject {
    PY_CELL(PyProfiler, PyObject)
    PY_FIELDS(JSValue, timer, PyList*, labels)
    static JSObject* allocateDefault(PyType* type)
    {
        auto* self = make<PyProfiler>(type);
        return self->labels = newList(), self;
    }
    struct Totals {
        void leave(int64_t elapsed, int64_t own) { --depth ? ++recursiveCalls : total += elapsed, inlined += own, ++calls; }
        int64_t total, inlined, calls, recursiveCalls, depth;
    };
    struct Entry : Totals {
        ssize label;
        std::map<Entry*, Totals> callees;
    };
    struct Context {
        Entry* entry;
        int64_t start, nested;
    };
    int64_t now()
    {
        TRY_OR(return monotonicTime(), !!timer.get());
        SetForScope scope(isInTimer, true);
        JSValue time = call(timer);
        return TRY_OR(return (reportUnraisable("Exception ignored while calling _lsprof timer %R", timer.get()), 0), !time ? std::nullopt : unit > 0 ? toInt64(time) : timeFromSeconds(time, Round::Floor));
    }
    JSValue enter(const void* key, const auto& label)
    {
        TRY_OR(return None, !isInTimer);
        ErrorSaver saver;
        auto [position, isNew] = entries.try_emplace(key);
        if (isNew)
            position->second.label = labels->size(), labels->append(label());
        ++position->second.depth, tracksCallees && !stack.isEmpty() ? ++stack.last().entry->callees[&position->second].depth : 0;
        return stack.append({ &position->second }), stack.last().start = now(), None;
    }
    JSValue leave(const void* key)
    {
        int64_t end = TRY_OR(return None, !isInTimer && !stack.isEmpty()) * now();
        auto [entry, start, nested] = stack.takeLast();
        if (key)
            entry = TRY_OR(return None, entries.contains(key) ? &entries[key] : nullptr);
        entry->leave(end - start, end - start - nested);
        TRY_OR(return None, !stack.isEmpty()), stack.last().nested += end - start;
        if (auto& callees = stack.last().entry->callees; tracksCallees && callees.contains(entry))
            callees[entry].leave(end - start, end - start - nested);
        return None;
    }
    PyBuiltin* builtinOf(JSValue callable, JSValue self)
    {
        if (typeOf(callable) == ty().method_descriptor && typeOf(self)->isSubtypeOf(as<PyDescriptor>(callable)->owner))
            callable = typeOf(callable)->tp_descr_get(callable, self, typeOf(self));
        return tracksBuiltins && isBuiltin(callable) ? as<PyBuiltin>(callable) : nullptr;
    }
    bool listen(bool isOn)
    {
        JSValue monitoring = TRY(sysAttr(ID(monitoring))), events = TRY(getAttr(monitoring, ID(events))), all = pyInt(0);
        TRY(!isOn || callAttr(monitoring, ID(use_tool_id), pyInt(2), ID(cProfile)));
        for (auto [event, method] : { std::pair { ID(PY_START), ID(_pystart_callback) }, { ID(PY_RESUME), ID(_pystart_callback) }, { ID(PY_THROW), ID(_pythrow_callback) }, { ID(PY_RETURN), ID(_pyreturn_callback) }, { ID(PY_YIELD), ID(_pyreturn_callback) },
                 { ID(PY_UNWIND), ID(_pyreturn_callback) }, { ID(CALL), ID(_ccall_callback) }, { ID(C_RETURN), ID(_creturn_callback) }, { ID(C_RAISE), ID(_creturn_callback) } })
            TRY(!!callAttr(monitoring, ID(register_callback), pyInt(2), TRY(getAttr(events, event)), isOn ? TRY(getAttr(this, method)) : None)), all = bitOr(all, getAttr(events, event));
        return SUCCEEDS(callAttr(monitoring, ID(set_events), pyInt(2), isOn ? all : pyInt(0))) && ((isEnabled = isOn) || SUCCEEDS(callAttr(monitoring, ID(free_tool_id), pyInt(2))));
    }
    std::map<const void*, Entry> entries;
    Vector<Context> stack;
    double unit { 0 };
    bool tracksCallees { true }, tracksBuiltins { true }, isEnabled { false }, isInTimer { false };
};
PY_STRUCT(profilerEntry, "_lsprof.profiler_entry", code, callcount, reccallcount, totaltime, inlinetime, calls)
PY_STRUCT(profilerSubentry, "_lsprof.profiler_subentry", code, callcount, reccallcount, totaltime, inlinetime)
PY_TYPE(profiler, "_lsprof.Profiler", PyProfiler, object)
INIT(profiler)(PyProfiler* self, JSValue timer /* = { } */, double unit, bool subcalls, bool builtins) { return TRY(!self->isInTimer || runtimeError("cannot initialize profiler in external timer")), self->timer = timer, self->unit = unit, self->tracksCallees = subcalls, self->tracksBuiltins = builtins, !!getAttr(TRY(sysAttr(ID(monitoring))), ID(MISSING)); }
DEF(profiler, getstats)(PyProfiler* self)
{
    PyList* result = newList();
    double factor = self->timer && self->unit > 0 ? self->unit : 1e-9;
    for (auto& [key, entry] : self->entries) {
        PyList* calls = newList();
        for (auto& [callee, totals] : entry.callees)
            totals.calls && calls->append(newStructSequence(TYPE(profilerSubentry), { self->labels->at(callee->label), pyInt(totals.calls), pyInt(totals.recursiveCalls), pyFloat(factor * totals.total), pyFloat(factor * totals.inlined) }));
        entry.calls && result->append(newStructSequence(TYPE(profilerEntry), { self->labels->at(entry.label), pyInt(entry.calls), pyInt(entry.recursiveCalls), pyFloat(factor * entry.total), pyFloat(factor * entry.inlined), entry.callees.empty() ? None : calls }));
    }
    return result;
}
DEF(profiler, enable)(PyProfiler* self, Opt<bool> subcalls, Opt<bool> builtins) { return self->tracksCallees = subcalls.value_or(self->tracksCallees), self->tracksBuiltins = builtins.value_or(self->tracksBuiltins), noneIf(self->listen(true)); }
DEF(profiler, disable)(PyProfiler* self)
{
    TRY(self->isInTimer ? runtimeError("cannot disable profiler in external timer") : !self->isEnabled || self->listen(false));
    while (!self->stack.isEmpty())
        self->leave(nullptr);
    return None;
}
DEF(profiler, clear)(PyProfiler* self) { return self->isInTimer ? runtimeError("cannot clear profiler in external timer") : (self->stack.clear(), self->entries.clear(), self->labels = newList(), None); }
DEF(profiler, _pystart_callback)(PyProfiler* self, JSValue code, JSValue) { return self->enter(std::bit_cast<void*>(code), [&] { return code; }); }
DEF(profiler, _pythrow_callback)(PyProfiler* self, JSValue code, JSValue, JSValue) { return self->enter(std::bit_cast<void*>(code), [&] { return code; }); }
DEF(profiler, _pyreturn_callback)(PyProfiler* self, JSValue code, JSValue, JSValue) { return self->leave(std::bit_cast<void*>(code)); }
DEF(profiler, _creturn_callback)(PyProfiler* self, JSValue, JSValue, JSValue callable, JSValue argument) { return self->leave(TRY_OR(return None, self->builtinOf(callable, argument))->def); }
DEF(profiler, _ccall_callback)(PyProfiler* self, JSValue, JSValue, JSValue callable, JSValue argument)
{
    PyBuiltin* function = TRY_OR(return None, self->builtinOf(callable, argument));
    return self->enter(function->def, [&] {
        JSValue method = function->self ? typeOf(function->self)->lookup(intern(function->def->name)) : JSValue(), module = getAttr(function, ID(__module__));
        return method ? repr(method) : isStr(module) ? format("<built-in method %S.%s>", module, function->def->name) : format("<built-in method %s>", function->def->name);
    });
}
PY_MODULE(lsprof, "_lsprof")(PyModule* module) { return module->add(TYPE(profiler)) && module->add(TYPE(profilerEntry)) && module->add(TYPE(profilerSubentry)); }

#include "PyProfiler.inc"

} // namespace JSC::Py
