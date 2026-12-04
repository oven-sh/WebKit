#pragma once

#include "PyCAPI.h"

// Every interpreter has a VM, and so a heap, of its own.

namespace JSC::Py {

struct InterpreterConfig {
    enum { UsesMainAllocator, AllowsFork, AllowsExec, AllowsThreads, AllowsDaemonThreads, ChecksExtensions, numberOfFlags };
    enum { DefaultLock, SharedLock, OwnLock };
    bool read(JSValue nameOrNamespace);
    bool update(JSValue dict, bool mayBePartial);
    int flags[numberOfFlags] { 0, 0, 0, 1, 0, 1 };
    int lock { OwnLock };
};
constexpr InterpreterConfig legacyConfig { { 1, 1, 1, 1, 1, 0 }, InterpreterConfig::SharedLock };
enum Whence { WHENCE_UNKNOWN, WHENCE_RUNTIME, WHENCE_LEGACY_CAPI, WHENCE_CAPI, WHENCE_XI, WHENCE_STDLIB };

using Interpreter = RefPtr<Runtime>;
std::optional<int64_t> toInterpreterID(JSValue);
Interpreter findInterpreter(int64_t id); // Does not raise.
Interpreter findInterpreter(JSValue id);
int64_t nextInterpreterID();
Interpreter createInterpreter(const InterpreterConfig&, int whence);
void destroyInterpreter(Interpreter&&);
void inInterpreter(Runtime*, const ScopedLambda<void()>&);

// An object on its way to another interpreter.
struct Shared {
    enum Kind { Immediate, Int, Float, Text, Data, Tuple, View, Marshalled, Function, Pickled, Queue, ChannelID, ChannelEnd };
    static std::optional<Kind> kindOf(JSValue);
    static std::optional<Shared> of(JSValue, bool fallsBack);
    static std::optional<Shared> pickled(JSValue);
    static std::optional<Shared> marshalled(JSValue, Kind = Marshalled);
    static std::optional<Shared> function(JSValue);
    static std::optional<Shared> script(JSValue, bool mustBePure);
    JSValue restore();
    Kind kind;
    int64_t number { 0 };
    String text { };
    std::string bytes { };
    Vector<Shared> items { };
    std::shared_ptr<void> held { };
    int end { 0 };
    bool resolves { false };
};
Failure notShareable(const char* text, JSValue object = { }); // Because of the pending exception.

struct UnboundNames {
    bool count(PyCode*, PySet* globalNames, PySet* attributeNames, PyDict* globals, PyDict* builtins);
    int attributes { 0 }, globals { 0 }, builtins { 0 }, unknown { 0 }, duplicates { 0 };
};
bool verifyStateless(PyCode*, PySet* globalNames, PyDict* globals, PyDict* builtins);
bool returnsOnlyNone(PyCode*);

} // namespace JSC::Py
