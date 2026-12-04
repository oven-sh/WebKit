#pragma once

#include "PyAST.h"

namespace JSC::Py {

enum class StartRule : uint8_t { File, Single, Eval, FunctionType };

// flags are the CompileFlag bits. The source holds no NUL unless it came from a file.
AST::Root* parse(AST::Arena&, std::span<const char> source, StartRule, JSValue filename, int flags, int featureVersion, JSValue module);
AST::Root* parseInteractively(AST::Arena&, const ScopedLambda<std::optional<std::string>(bool isFirst)>& readLine, JSValue filename, int flags, JSString*& source);

} // namespace JSC::Py
