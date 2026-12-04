#pragma once

#include "PyCAPI.h"
#include "PyOpcodes.h"
#include "PySymbolTable.h"

namespace JSC::Py {

constexpr AST::Location noLocation { -1, -1, -1, -1 };
constexpr AST::Location nextLocation { -2, -2, -2, -2 };
constexpr int stackUseGuideline = 30;

// One object for all equal constants of a compilation.
class ConstantCache {
public:
    explicit ConstantCache(AST::Arena&);
    JSValue merge(JSValue, bool recursive);
    AST::Arena& arena;

private:
    PyDict* m_byKey;
};

struct CodeUnit {
    struct Instruction {
        Op op;
        int arg;
        AST::Location location;
    };

    // Of a merged constant.
    int addConstant(JSValue value)
    {
        auto result = constantIndices.add(JSValue::encode(value), constants.size());
        if (result.isNewEntry)
            constants.append(value);
        return result.iterator->value;
    }

    JSString* name { nullptr };
    JSString* qualname { nullptr };
    Vector<JSValue, 8> constants;
    UncheckedKeyHashMap<EncodedJSValue, int, EncodedJSValueHash, EncodedJSValueHashTraits> constantIndices;
    NameMap names;
    NameMap varnames;
    NameMap cellvars;
    NameMap freevars;
    NameMap hiddenFast;
    int argCount { 0 };
    int positionalOnlyCount { 0 };
    int keywordOnlyCount { 0 };
    int parameterCount { 0 };
    int firstLine { 0 };
    Vector<Instruction> instructions; // Jumps name labels.
    Vector<Instruction> annotationsCode;
    Vector<int> labels;
};

PyCode* optimizeAndAssemble(CodeUnit&, ConstantCache&, int flags, JSValue filename, bool optimizes = true);

// For the tests of the stages of the compiler.
struct PyInstructionSequence : PyObject {
    PY_CELL(PyInstructionSequence, PyObject)
    PY_FIELDS(PyList*, nested)
    static PyInstructionSequence* create();
    static void copy(auto& from, auto& to) { to.instructions = from.instructions, to.annotationsCode = from.annotationsCode, to.labels = from.labels; }
    Vector<CodeUnit::Instruction> instructions, annotationsCode;
    Vector<int> labels;
};

} // namespace JSC::Py
