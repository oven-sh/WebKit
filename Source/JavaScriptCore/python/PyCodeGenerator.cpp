#include "config.h"

#include "PyCode.h"
#include "PyFlowGraph.h"
#include "PyInlines.h"
#include <wtf/SetForScope.h>

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py {

JSString* cleanDocString(JSString* doc)
{
    TRY(utf8(doc = TRY(expandTabs(doc, 8))));
    StringView text = view(doc);
    unsigned length = text.length();
    auto skipSpaces = [&](unsigned i, unsigned limit) {
        for (; limit && i < length && text[i] == ' '; --limit)
            ++i;
        return i;
    };
    auto nextLine = [&](unsigned i) { return std::min<size_t>(text.find('\n', i), length - 1) + 1; };
    if (!length)
        return doc;
    std::optional<unsigned> margin;
    for (unsigned line = nextLine(0); line < length; line = nextLine(line)) {
        unsigned content = skipSpaces(line, length);
        if (content < length && text[content] != '\n')
            margin = std::min(margin.value_or(length), content - line);
    }
    if (text[0] != ' ' && !margin.value_or(0))
        return doc;
    StringBuilder result;
    for (unsigned line = 0; line < length; line = nextLine(line)) {
        line = skipSpaces(line, line ? margin.value_or(0) : length);
        result.append(text.substring(line, nextLine(line) - line));
    }
    return jsString(vm(), result.toString());
}

namespace AST {
namespace {

using enum Op;
using enum Context;
using Label = int;
using Loc = const Location&;
constexpr Label noLabel = -1;
constexpr Location NOWHERE = noLocation;

enum class ScopeType : uint8_t { Module, Class, Function, AsyncFunction, Lambda, Comprehension, Annotations };

struct FrameBlock {
    enum Type : uint8_t { WhileLoop, ForLoop, AsyncForLoop, TryExcept, FinallyTry, FinallyEnd, ExceptionHandler, ExceptionGroupHandler, HandlerCleanup, With, AsyncWith, PopValue, Other };
    Type type;
    Location location;
    Label start { noLabel };
    Label exit { noLabel };
    Seq<Stmt*> finalBody { nullptr };
    JSString* name { nullptr };
};

struct Unit : CodeUnit {
    PyInstructionSequence* sequence { nullptr };
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Unit);
    Block* block;
    ScopeType scopeType;
    JSString* privateName;
    NameMap staticAttributes;
    Vector<std::pair<AnnAssign*, int>> deferredAnnotations; // With the index in __conditional_annotations__, or -1.
    Vector<FrameBlock, 4> frameBlocks;
    int nextConditionalAnnotation { 0 };
    int inlinedComprehensionDepth { 0 };
    bool inConditionalBlock { false };
};

struct PatternContext {
    Vector<JSString*, 4> stores;
    Vector<Label, 4> failPop; // failPop[n] pops n values.
    bool allowIrrefutable { false };
    int onTop { 0 };
};

bool isStarred(Node* node) { return node->is<Starred>() || node->is<MatchStar>(); }
bool hasStarred(Seq<Expr*> items) { return std::ranges::any_of(items, isStarred); }
bool hasUnpackedKeywords(Seq<Keyword*> keywords) { return std::ranges::any_of(keywords, [](Keyword* keyword) { return !keyword->arg; }); }
bool isWildcard(Pattern* p) { return p->is<MatchAs>() && !p->as<MatchAs>().name; }
bool isConstantSlice(Slice& s) { return forEachChild(&s, [](Node* child) { return child->is<Constant>(); }); }
bool isTwoPartSlice(Expr* e) { return e->is<Slice>() && !e->as<Slice>().step && !isConstantSlice(e->as<Slice>()); }
Location onLine(int line, int column = 0) { return { line, column, line, column }; }

Vector<JSString*> sortedNames(NameMap& names, auto filter)
{
    Vector<JSString*> result;
    for (auto [name, value] : names) {
        if (filter(value))
            result.append(name);
    }
    std::ranges::sort(result, [](JSString* a, JSString* b) { return compareStrings(a, b) < 0; });
    return result;
}

PyType* inferType(Expr* e)
{
    switch (e->kind) {
    case Kind::Tuple: return ty().tuple;
    case Kind::List:
    case Kind::ListComp: return ty().list;
    case Kind::Dict:
    case Kind::DictComp: return ty().dict;
    case Kind::Set:
    case Kind::SetComp: return ty().set;
    case Kind::GeneratorExp: return ty().generator;
    case Kind::Lambda: return ty().function;
    case Kind::TemplateStr:
    case Kind::Interpolation: return ty().Template;
    case Kind::JoinedStr:
    case Kind::FormattedValue: return ty().str;
    case Kind::Constant: return typeOf(e->as<Constant>().value);
    default: return nullptr;
    }
}

Location startingAtAttribute(Location location, Attribute& attribute)
{
    if (location.lineno == attribute.end_lineno)
        return location;
    location.lineno = attribute.end_lineno;
    int length = Str(attribute.attr).size();
    if (length <= attribute.end_col_offset)
        location.col_offset = attribute.end_col_offset - length;
    else
        location.col_offset = location.end_col_offset = -1;
    location.end_lineno = std::max(location.lineno, location.end_lineno);
    if (location.lineno == location.end_lineno)
        location.end_col_offset = std::max(location.col_offset, location.end_col_offset);
    return location;
}

// After the first error nothing more is visited and what has been emitted is dropped.
struct CodeGenerator {
    Arena& arena;
    SymbolTable& symbols;
    JSValue filename;
    JSValue module;
    int flags;
    int optimize;
    PyInstructionSequence* sequence;
    PyList* constantsOfLastUnit { nullptr };
    ConstantCache constants { arena };
    Vector<std::unique_ptr<Unit>, 8> units { };
    Unit* u { nullptr };
    bool interactive { false };
    bool failed { false };
    int warningsDisabled { 0 };

    template<typename... Arguments> void error(Loc location, const char* text, const Arguments&... arguments)
    {
        if (!std::exchange(failed, true))
            raiseSyntaxError(format(text, arguments...), filename, location);
    }
    template<typename... Arguments> void warn(Loc location, const char* text, const Arguments&... arguments)
    {
        if (!failed && !warningsDisabled)
            failed = !emitSyntaxWarning(format(text, arguments...), filename, location.lineno, location.col_offset + 1, location.end_lineno, location.end_col_offset + 1, module);
    }
    void internalError(const char* text, int value)
    {
        if (!std::exchange(failed, true))
            systemError(text, value);
    }

    bool futureAnnotations() { return flags & CO_FUTURE_ANNOTATIONS; }
    JSString* mangled(JSString* name) { return maybeMangle(arena, u->privateName, u->block, name); }
    JSString* keepName(StringView name) { return arena.keep(intern(name)); }

    void emit(Loc location, Op op, ssize arg = 0) { u->instructions.append({ op, static_cast<int>(arg), location }); }
    void emitName(Loc location, Op op, NameMap& table, JSString* name, int shift = 0, int low = 0) { emit(location, op, table.indexOf(mangled(name)) << shift | low); }
    void insert(int position, Loc location, Op op, int arg = 0)
    {
        u->instructions.insert(position, CodeUnit::Instruction { op, arg, location });
        for (int& target : u->labels)
            target += target >= position;
    }
    Label newLabel()
    {
        u->labels.append(-1);
        return u->labels.size() - 1;
    }
    void bind(Label label) { u->labels[label] = u->instructions.size(); }
    int addConstant(JSValue value)
    {
        if (value && !failed && (value = constants.merge(value, true)))
            return u->addConstant(value);
        failed = true;
        return 0;
    }
    void loadConstant(Loc location, JSValue value) { emit(location, LOAD_CONST, addConstant(value)); }
    void loadNames(Loc location, const auto& items, auto projection)
    {
        Vector<JSValue, 8> names;
        for (auto item : items)
            names.append(std::invoke(projection, item));
        loadConstant(location, newTuple(names.span()));
    }
    void visitOrNone(Expr* e, Loc location) { e ? visit(e) : loadConstant(location, None); }
    void rotate(Loc location, int count)
    {
        for (; count > 1; --count)
            emit(location, SWAP, count);
    }
    template<typename T> void visit(Seq<T> nodes, ssize first = 0)
    {
        for (ssize i = first; i < nodes.size(); ++i)
            visit(nodes[i]);
    }

    // Scopes.

    void setQualname()
    {
        JSString* base = nullptr;
        size_t depth = units.size() - 1;
        if (depth > 1) {
            Unit* parent = units[depth - 1].get();
            if (parent->scopeType == ScopeType::Annotations) {
                if (depth == 2) {
                    u->qualname = u->name;
                    return;
                }
                parent = units[depth - 2].get();
            }
            bool isNamed = u->scopeType == ScopeType::Function || u->scopeType == ScopeType::AsyncFunction || u->scopeType == ScopeType::Class;
            if (!isNamed || parent->block->scope(mangle(parent->privateName, u->name)) != GlobalExplicit) {
                bool inFunction = parent->scopeType == ScopeType::Function || parent->scopeType == ScopeType::AsyncFunction || parent->scopeType == ScopeType::Lambda;
                base = inFunction ? format("%U.<locals>", parent->qualname) : parent->qualname;
            }
        }
        for (JSString* part : { u->block->functionName, u->name }) {
            if (part)
                base = base ? format("%U.%U", base, part) : part;
        }
        u->qualname = arena.keep(base);
    }

    void enterScope(JSString* name, ScopeType type, const void* key, int line, JSString* privateName = nullptr)
    {
        auto unit = makeUnique<Unit>();
        Block* block = unit->block = symbols.lookup(key);
        unit->scopeType = type;
        unit->name = name;
        unit->firstLine = line;
        unit->privateName = privateName || !u ? privateName : u->privateName;
        unit->parameterCount = block->varnames.size();
        for (JSString* parameter : block->varnames)
            unit->varnames.indexOf(parameter);
        for (JSString* cell : sortedNames(block->symbols, [](int symbol) { return scopeOf(symbol) == Cell || symbol & DefComprehensionCell; }))
            unit->cellvars.indexOf(cell);
        if (block->needsClassClosure)
            unit->cellvars.indexOf(ID(__class__));
        if (block->needsClassDict)
            unit->cellvars.indexOf(ID(__classdict__));
        if (block->hasConditionalAnnotations)
            unit->cellvars.indexOf(ID(__conditional_annotations__));
        for (JSString* free : sortedNames(block->symbols, [](int symbol) { return scopeOf(symbol) == Free || symbol & DefFreeClass; }))
            unit->freevars.add(free, unit->cellvars.size() + unit->freevars.size());
        if (sequence && (unit->sequence = u ? PyInstructionSequence::create() : sequence) != sequence)
            u->sequence->nested->append(unit->sequence);
        u = unit.get();
        units.append(WTF::move(unit));

        Location location = onLine(line);
        if (type == ScopeType::Module)
            location.lineno = 0;
        else
            setQualname();
        if (block->coroutine || block->generator) {
            emit(onLine(line, -1), RETURN_GENERATOR);
            emit(onLine(line, -1), POP_TOP);
        }
        emit(location, RESUME, RESUME_AT_FUNC_START);
        if (type == ScopeType::Module)
            emit(location, ANNOTATIONS_PLACEHOLDER);
    }

    void enterFunctionScope(JSString* name, ScopeType type, Node* node, int line, Arguments* arguments)
    {
        enterScope(name, type, node, line);
        u->argCount = arguments->args.size();
        u->positionalOnlyCount = arguments->posonlyargs.size();
        u->keywordOnlyCount = arguments->kwonlyargs.size();
    }

    PyCode* exitScope(bool returnNone)
    {
        Block* block = u->block;
        int codeFlags = flags & PyCF_MASK;
        if (block->isFunctionLike()) {
            codeFlags |= CO_NEWLOCALS | CO_OPTIMIZED | (block->nested ? CO_NESTED : 0) | (!block->generator ? 0 : block->coroutine ? CO_ASYNC_GENERATOR : CO_GENERATOR)
                | (block->varargs ? CO_VARARGS : 0) | (block->varkeywords ? CO_VARKEYWORDS : 0) | (block->hasDocstring ? CO_HAS_DOCSTRING : 0) | (block->method ? CO_METHOD : 0);
        }
        if (block->coroutine && !block->generator)
            codeFlags |= CO_COROUTINE;
        if (returnNone)
            loadConstant(NOWHERE, None);
        emit(NOWHERE, RETURN_VALUE);
        if (u->sequence)
            PyInstructionSequence::copy(*u, *u->sequence), constantsOfLastUnit = arena.keep(newList(u->constants.span()));
        PyCode* code = failed ? nullptr : arena.keep(optimizeAndAssemble(*u, constants, codeFlags, filename));
        failed = !code;
        units.removeLast();
        u = units.isEmpty() ? nullptr : units.last().get();
        return code;
    }

    Scope referenceType(JSString* name)
    {
        if (u->scopeType == ScopeType::Class && (name == ID(__class__) || name == ID(__classdict__) || name == ID(__conditional_annotations__)))
            return Cell;
        return u->block->scope(name);
    }

    void makeClosure(Loc location, PyCode* code, int attributes = 0)
    {
        if (!code)
            return;
        if (code->freeCount) {
            for (JSValue name : code->localNames->span().last(code->freeCount)) {
                int index = (referenceType(asString(name)) == Cell ? u->cellvars : u->freevars).get(asString(name), -1);
                if (index < 0)
                    internalError("free variable not found while making a closure on line %d", location.lineno);
                emit(location, LOAD_CLOSURE, index);
            }
            attributes |= MAKE_FUNCTION_CLOSURE;
            emit(location, BUILD_TUPLE, code->freeCount);
        }
        loadConstant(location, code);
        emit(location, MAKE_FUNCTION);
        for (int attribute : { MAKE_FUNCTION_CLOSURE, MAKE_FUNCTION_ANNOTATE, MAKE_FUNCTION_KWDEFAULTS, MAKE_FUNCTION_DEFAULTS }) {
            if (attributes & attribute)
                emit(location, SET_FUNCTION_ATTRIBUTE, attribute);
        }
    }

    void name(Loc location, JSString* unmangled, Context context)
    {
        JSString* id = mangled(unmangled);
        Block* block = u->block;
        Scope scope = block->scope(id);
        auto pick = [&](Op load, Op store, Op del) { return context == Load ? load : context == Store ? store : del; };
        auto loadClassDict = [&] { emit(location, LOAD_DEREF, u->freevars.indexOf(ID(__classdict__))); };
        bool inClass = block->type == Block::Class;
        if (scope == Local && (block->isFunctionLike() || u->hiddenFast.get(id)))
            return emit(location, pick(LOAD_FAST, STORE_FAST, DELETE_FAST), u->varnames.indexOf(id));
        if (scope == Free || scope == Cell) {
            int index = (scope == Free ? u->freevars : u->cellvars).indexOf(id);
            if (context == Load && inClass && !u->inlinedComprehensionDepth)
                emit(location, LOAD_LOCALS);
            else if (context == Load && block->canSeeClassScope)
                loadClassDict();
            else
                return emit(location, pick(LOAD_DEREF, STORE_DEREF, DELETE_DEREF), index);
            return emit(location, LOAD_FROM_DICT_OR_DEREF, index);
        }
        Op op;
        if (scope != GlobalExplicit && !(scope == GlobalImplicit && block->isFunctionLike()))
            op = pick(inClass && u->inlinedComprehensionDepth ? LOAD_GLOBAL : LOAD_NAME, STORE_NAME, DELETE_NAME);
        else if (context == Load && block->canSeeClassScope && scope == GlobalImplicit) {
            loadClassDict();
            op = LOAD_FROM_DICT_OR_GLOBALS;
        } else
            op = pick(LOAD_GLOBAL, STORE_GLOBAL, DELETE_GLOBAL);
        emit(location, op, u->names.indexOf(id) << (op == LOAD_GLOBAL));
    }

    // Blocks that break, continue and return have to leave.

    void pushBlock(const FrameBlock& block)
    {
        if (u->frameBlocks.size() >= CO_MAXBLOCKS)
            error(block.location, "too many statically nested blocks");
        u->frameBlocks.append(block);
        warningsDisabled += block.type == FrameBlock::FinallyEnd;
    }
    void popBlock() { warningsDisabled -= u->frameBlocks.takeLast().type == FrameBlock::FinallyEnd; }
    void visitInBlock(const FrameBlock& block, Seq<Stmt*> body)
    {
        pushBlock(block);
        visit(body);
        popBlock();
    }

    void yieldFrom(Loc location, ResumeOparg resume, Label alsoAtSend = noLabel)
    {
        Label send = newLabel(), fail = newLabel(), exit = newLabel();
        loadConstant(location, None);
        if (alsoAtSend != noLabel)
            bind(alsoAtSend);
        bind(send);
        emit(location, SEND, exit);
        emit(location, SETUP_FINALLY, fail);
        emit(location, YIELD_VALUE, 1);
        emit(NOWHERE, POP_BLOCK);
        emit(location, RESUME, resume);
        emit(location, JUMP_NO_INTERRUPT, send);
        bind(fail);
        emit(location, CLEANUP_THROW);
        bind(exit);
        emit(location, END_SEND);
    }

    void await(Loc location, int kind)
    {
        emit(location, GET_AWAITABLE, kind);
        emit(location, PUSH_NULL);
        yieldFrom(location, RESUME_AFTER_AWAIT);
    }

    void awaitNext(Loc location, Label send, Label exhausted)
    {
        emit(location, SETUP_FINALLY, exhausted);
        emit(location, GET_ANEXT);
        emit(location, PUSH_NULL);
        yieldFrom(location, RESUME_AFTER_AWAIT, send);
        emit(location, POP_BLOCK);
    }

    void yield(Loc location)
    {
        if (u->block->generator && u->block->coroutine)
            emit(location, CALL_INTRINSIC_1, INTRINSIC_ASYNC_GEN_WRAP);
        emit(location, YIELD_VALUE, 0);
        emit(location, RESUME, RESUME_AFTER_YIELD);
    }

    void callExitWithNones(Loc location, bool isAsync)
    {
        for (int i = 0; i < 3; ++i)
            loadConstant(location, None);
        emit(location, CALL, 3);
        if (isAsync)
            await(location, 2);
        emit(location, POP_TOP);
    }

    void endLoop(Label exhausted)
    {
        bind(exhausted);
        emit(NOWHERE, END_FOR);
        emit(NOWHERE, POP_ITER);
    }

    void enterHandler(Loc location, Label handler, Label cleanup)
    {
        bind(handler);
        emit(location, SETUP_CLEANUP, cleanup);
        emit(location, PUSH_EXC_INFO);
    }

    void leaveHandler(Loc location)
    {
        emit(location, POP_BLOCK);
        emit(location, POP_EXCEPT);
    }

    void popExceptAndReraise(Label cleanup)
    {
        bind(cleanup);
        emit(NOWHERE, COPY, 3);
        emit(NOWHERE, POP_EXCEPT);
        emit(NOWHERE, RERAISE, 1);
    }

    void clearName(Loc location, JSString* id)
    {
        if (!id)
            return;
        loadConstant(location, None);
        name(location, id, Store);
        name(location, id, Del);
    }

    void unwind(Location& location, const FrameBlock& block, bool preserveTop)
    {
        auto swap = [&](int depth) {
            if (preserveTop)
                emit(location, SWAP, depth);
        };
        switch (block.type) {
        case FrameBlock::ForLoop:
            swap(3);
            emit(location, POP_TOP);
            return emit(location, POP_TOP);
        case FrameBlock::AsyncForLoop:
        case FrameBlock::PopValue:
            swap(2);
            return emit(location, POP_TOP);
        case FrameBlock::TryExcept:
            return emit(location, POP_BLOCK);
        case FrameBlock::FinallyTry:
            emit(location, POP_BLOCK);
            preserveTop ? visitInBlock({ FrameBlock::PopValue, location }, block.finalBody) : visit(block.finalBody);
            location = NOWHERE;
            return;
        case FrameBlock::FinallyEnd:
            swap(2);
            emit(location, POP_TOP);
            swap(2);
            return leaveHandler(location);
        case FrameBlock::With:
        case FrameBlock::AsyncWith:
            location = block.location;
            emit(location, POP_BLOCK);
            swap(3);
            swap(2);
            callExitWithNones(location, block.type == FrameBlock::AsyncWith);
            location = NOWHERE;
            return;
        case FrameBlock::HandlerCleanup:
            if (block.name)
                emit(location, POP_BLOCK);
            swap(2);
            leaveHandler(location);
            return clearName(location, block.name);
        default:
            return;
        }
    }

    std::optional<FrameBlock> unwindAll(Location& location, bool preserveTop, bool stopAtLoop)
    {
        if (u->frameBlocks.isEmpty())
            return std::nullopt;
        FrameBlock top = u->frameBlocks.last();
        if (top.type == FrameBlock::ExceptionGroupHandler)
            error(location, "'break', 'continue' and 'return' cannot appear in an except* block");
        if (stopAtLoop && top.type <= FrameBlock::AsyncForLoop)
            return top;
        popBlock();
        unwind(location, top, preserveTop);
        auto loop = unwindAll(location, preserveTop, stopAtLoop);
        pushBlock(top);
        return loop;
    }

    // Annotations and type parameters.

    void enterAnnotationScope(Loc location, const void* key, JSString* scopeName)
    {
        constexpr int valueWithFakeGlobals = 2;
        enterScope(scopeName, ScopeType::Annotations, key, location.lineno);
        u->positionalOnlyCount = 1;
        Label body = newLabel();
        emit(location, LOAD_FAST, 0);
        loadConstant(location, jsNumber(valueWithFakeGlobals));
        compare(location, CompareOperator::Gt);
        emit(location, POP_JUMP_IF_FALSE, body);
        emit(location, LOAD_COMMON_CONSTANT, CONSTANT_NOTIMPLEMENTEDERROR);
        emit(location, RAISE_VARARGS, 1);
        bind(body);
    }

    void exitAnnotateFunction(Loc location)
    {
        emit(location, RETURN_VALUE);
        PyCode* code = exitScope(true);
        if (code)
            code->localNames->set(0, ID(format));
        makeClosure(location, code);
    }

    void deferredAnnotations(Loc location)
    {
        Unit* owner = u;
        if (owner->deferredAnnotations.isEmpty())
            return;
        bool isClass = owner->scopeType == ScopeType::Class;
        if (!isClass)
            owner->instructions.swap(owner->annotationsCode);
        enterAnnotationScope(location, secondKey(owner->block), ID(__annotate__));
        emit(location, BUILD_MAP, 0);
        for (auto [s, index] : owner->deferredAnnotations) {
            Label notSet = newLabel();
            if (index != -1) {
                loadConstant(*s, jsNumber(index));
                emitName(*s, isClass ? LOAD_DEREF : LOAD_GLOBAL, isClass ? u->freevars : u->names, ID(__conditional_annotations__));
                emit(*s, CONTAINS_OP, 0);
                emit(*s, POP_JUMP_IF_FALSE, notSet);
            }
            visit(s->annotation);
            emit(*s, COPY, 2);
            loadConstant(*s, mangle(u->privateName, s->target->as<Name>().id));
            emit(location, STORE_SUBSCR);
            bind(notSet);
        }
        exitAnnotateFunction(location);
        name(location, isClass ? ID(__annotate_func__) : ID(__annotate__), Store);
        if (!isClass)
            owner->instructions.swap(owner->annotationsCode);
    }

    void visitUnpackingStar(Expr* e, Loc location)
    {
        if (!e->is<Starred>())
            return visit(e);
        visit(e->as<Starred>().value);
        emit(location, UNPACK_SEQUENCE, 1);
    }

    void loadSourceText(Expr* e) { loadConstant(*e, failed ? nullptr : unparse(e)); }

    int functionAnnotations(FunctionDef& s)
    {
        Arguments* a = s.args;
        if (!symbols.lookup(a)->annotationsUsed)
            return 0;
        enterAnnotationScope(s, a, ID(__annotate__));
        int count = 0;
        auto annotate = [&](JSString* id, Expr* annotation) {
            if (!annotation)
                return;
            loadConstant(s, mangled(id));
            futureAnnotations() ? loadSourceText(annotation) : visitUnpackingStar(annotation, s);
            ++count;
        };
        auto parameter = [&](Arg* arg) {
            if (arg)
                annotate(arg->arg, arg->annotation);
        };
        std::ranges::for_each(a->posonlyargs, parameter);
        std::ranges::for_each(a->args, parameter);
        parameter(a->vararg);
        std::ranges::for_each(a->kwonlyargs, parameter);
        parameter(a->kwarg);
        annotate(ID(return), s.returns);
        emit(s, BUILD_MAP, count);
        exitAnnotateFunction(s);
        return MAKE_FUNCTION_ANNOTATE;
    }

    void lazyValue(Loc location, Expr* e, JSString* scopeName, const void* key, bool allowStarred = false)
    {
        loadConstant(location, tupleOf(jsNumber(1)));
        enterAnnotationScope(location, key, scopeName);
        allowStarred ? visitUnpackingStar(e, location) : visit(e);
        emit(location, RETURN_VALUE);
        makeClosure(location, exitScope(false), MAKE_FUNCTION_DEFAULTS);
    }

    void enterTypeParameterScope(JSString* owner, Seq<TypeParam*> parameters, int line, JSString* privateName = nullptr)
    {
        enterScope(arena.keep(format("<generic parameters of %U>", owner)), ScopeType::Annotations, parameters.data(), line, privateName);
    }

    void typeParameters(Seq<TypeParam*> parameters)
    {
        bool seenDefault = false;
        for (TypeParam* p : parameters) {
            auto* variable = p->tryAs<TypeVar>();
            JSString* id = viewAs<ParamSpec>(p).name;
            loadConstant(*p, id);
            if (variable && variable->bound) {
                lazyValue(*variable->bound, variable->bound, id, p);
                emit(*p, CALL_INTRINSIC_2, variable->bound->is<Tuple>() ? INTRINSIC_TYPEVAR_WITH_CONSTRAINTS : INTRINSIC_TYPEVAR_WITH_BOUND);
            } else
                emit(*p, CALL_INTRINSIC_1, variable ? INTRINSIC_TYPEVAR : p->is<ParamSpec>() ? INTRINSIC_PARAMSPEC : INTRINSIC_TYPEVARTUPLE);
            if (Expr* value = variable ? variable->default_value : viewAs<ParamSpec>(p).default_value) {
                seenDefault = true;
                lazyValue(*value, value, id, variable ? secondKey(p) : p, p->is<TypeVarTuple>());
                emit(*p, CALL_INTRINSIC_2, INTRINSIC_SET_TYPEPARAM_DEFAULT);
            } else if (seenDefault)
                error(*p, "non-default type parameter '%U' follows default type parameter", id);
            emit(*p, COPY, 1);
            name(*p, id, Store);
        }
        emit(*parameters[0], BUILD_TUPLE, parameters.size());
    }

    void callTypeParameterScope(Loc location, int argumentCount = 0)
    {
        makeClosure(location, exitScope(false));
        argumentCount ? emit(location, SWAP, argumentCount + 1) : emit(location, PUSH_NULL);
        emit(location, CALL, std::max(argumentCount - 1, 0));
    }

    // Definitions.

    void body(Loc location, Seq<Stmt*> statements)
    {
        if (futureAnnotations() && u->block->annotationsUsed)
            emit(location, SETUP_ANNOTATIONS);
        if (u->block->hasDocstring && !failed) {
            loadConstant(*statements[0]->as<ExprStmt>().value, cleanDocString(docString(statements)));
            name(NOWHERE, ID(__doc__), Store);
        }
        visit(statements, u->block->hasDocstring);
        deferredAnnotations(location);
    }

    int defaultArguments(Loc location, Arguments* a)
    {
        visit(a->defaults);
        if (!a->defaults.isEmpty())
            emit(location, BUILD_TUPLE, a->defaults.size());
        int keywordDefaults = 0;
        for (ssize i = 0; i < a->kwonlyargs.size(); ++i) {
            if (!a->kw_defaults[i])
                continue;
            ++keywordDefaults;
            loadConstant(location, mangled(a->kwonlyargs[i]->arg));
            visit(a->kw_defaults[i]);
        }
        if (keywordDefaults)
            emit(location, BUILD_MAP, keywordDefaults);
        return (a->defaults.isEmpty() ? 0 : MAKE_FUNCTION_DEFAULTS) | (keywordDefaults ? MAKE_FUNCTION_KWDEFAULTS : 0);
    }

    void wrapInStopIterationHandler()
    {
        Label handler = newLabel();
        insert(u->instructions.findIf([](auto& i) { return i.op == RETURN_GENERATOR; }) + 2, NOWHERE, SETUP_CLEANUP, handler);
        loadConstant(NOWHERE, None);
        emit(NOWHERE, RETURN_VALUE);
        bind(handler);
        emit(NOWHERE, CALL_INTRINSIC_1, INTRINSIC_STOPITERATION_ERROR);
        emit(NOWHERE, RERAISE, 1);
    }

    void decorateAndStore(Stmt& s, Seq<Expr*> decorators, JSString* id)
    {
        for (Expr* decorator : decorators | std::views::reverse)
            emit(*decorator, CALL, 0);
        name(s, id, Store);
    }

    void functionDefinition(FunctionDef& s)
    {
        visit(s.decorator_list);
        int firstLine = s.decorator_list.isEmpty() ? s.lineno : s.decorator_list[0]->lineno;
        int attributes = defaultArguments(s, s.args);
        int passedDefaults = std::popcount<unsigned>(attributes);
        if (!s.type_params.isEmpty()) {
            rotate(s, passedDefaults);
            enterTypeParameterScope(s.name, s.type_params, firstLine);
            u->argCount = passedDefaults;
            typeParameters(s.type_params);
            for (int i = 0; i < passedDefaults; ++i)
                emit(s, LOAD_FAST, i);
        }
        attributes |= functionAnnotations(s);

        enterFunctionScope(s.name, s.is<FunctionDef>() ? ScopeType::Function : ScopeType::AsyncFunction, &s, firstLine, s.args);
        if (u->block->hasDocstring && !failed)
            addConstant(cleanDocString(docString(s.body)));
        bool suspends = u->block->coroutine || u->block->generator;
        if (suspends)
            pushBlock({ FrameBlock::Other, NOWHERE });
        visit(s.body, u->block->hasDocstring);
        if (suspends)
            wrapInStopIterationHandler();
        makeClosure(s, exitScope(true), attributes);

        if (!s.type_params.isEmpty()) {
            emit(s, SWAP, 2);
            emit(s, CALL_INTRINSIC_2, INTRINSIC_SET_FUNCTION_TYPE_PARAMS);
            callTypeParameterScope(s, passedDefaults);
        }
        decorateAndStore(s, s.decorator_list, s.name);
    }

    void classDefinition(ClassDef& s)
    {
        visit(s.decorator_list);
        int firstLine = s.decorator_list.isEmpty() ? s.lineno : s.decorator_list[0]->lineno;
        bool isGeneric = !s.type_params.isEmpty();
        if (isGeneric) {
            enterTypeParameterScope(s.name, s.type_params, firstLine, s.name);
            typeParameters(s.type_params);
            name(s, STR(".type_params"), Store);
        }

        enterScope(s.name, ScopeType::Class, &s, firstLine, s.name);
        Location start = onLine(firstLine);
        name(start, ID(__name__), Load);
        name(start, ID(__module__), Store);
        loadConstant(start, u->qualname);
        name(start, ID(__qualname__), Store);
        loadConstant(start, jsNumber(firstLine));
        name(start, ID(__firstlineno__), Store);
        if (isGeneric) {
            name(start, STR(".type_params"), Load);
            name(start, ID(__type_params__), Store);
        }
        if (u->block->needsClassDict) {
            emit(start, LOAD_LOCALS);
            emitName(start, STORE_DEREF, u->cellvars, ID(__classdict__));
        }
        if (u->block->hasConditionalAnnotations) {
            emit(start, BUILD_SET, 0);
            emitName(start, STORE_DEREF, u->cellvars, ID(__conditional_annotations__));
        }
        body(start, s.body);
        loadNames(NOWHERE, sortedNames(u->staticAttributes, [](int) { return true; }), std::identity());
        name(NOWHERE, ID(__static_attributes__), Store);
        if (u->block->needsClassDict) {
            emitName(NOWHERE, LOAD_CLOSURE, u->cellvars, ID(__classdict__));
            name(NOWHERE, ID(__classdictcell__), Store);
        }
        if (u->block->needsClassClosure) {
            emitName(NOWHERE, LOAD_CLOSURE, u->cellvars, ID(__class__));
            emit(NOWHERE, COPY, 1);
            name(NOWHERE, ID(__classcell__), Store);
        } else
            loadConstant(NOWHERE, None);
        emit(NOWHERE, RETURN_VALUE);
        PyCode* code = exitScope(true);

        emit(s, LOAD_BUILD_CLASS);
        emit(s, PUSH_NULL);
        makeClosure(s, code);
        loadConstant(s, s.name);
        if (isGeneric) {
            name(s, STR(".type_params"), Load);
            emit(s, CALL_INTRINSIC_1, INTRINSIC_SUBSCRIPT_GENERIC);
            name(s, STR(".generic_base"), Store);
        }
        callWith(s, 2, s.bases, s.keywords, isGeneric ? STR(".generic_base") : nullptr);
        if (isGeneric)
            callTypeParameterScope(s);
        decorateAndStore(s, s.decorator_list, s.name);
    }

    void typeAlias(TypeAlias& s)
    {
        JSString* id = s.name->as<Name>().id;
        bool isGeneric = !s.type_params.isEmpty();
        if (isGeneric)
            enterTypeParameterScope(id, s.type_params, s.lineno);
        loadConstant(s, id);
        isGeneric ? typeParameters(s.type_params) : loadConstant(s, None);
        lazyValue(s, s.value, id, &s);
        emit(s, BUILD_TUPLE, 3);
        emit(s, CALL_INTRINSIC_1, INTRINSIC_TYPEALIAS);
        if (isGeneric)
            callTypeParameterScope(s);
        name(s, id, Store);
    }

    void lambda(Lambda& e)
    {
        int attributes = defaultArguments(e, e.args);
        enterFunctionScope(STR("<lambda>"), ScopeType::Lambda, &e, e.lineno, e.args);
        visit(e.body);
        if (!u->block->generator)
            emit(*e.body, RETURN_VALUE);
        makeClosure(e, exitScope(!u->block->generator), attributes);
    }

    // Conditions.

    void compare(Loc location, CompareOperator op)
    {
        using enum CompareOperator;
        if (op >= Is)
            return emit(location, op <= IsNot ? IS_OP : CONTAINS_OP, op == IsNot || op == NotIn);
        static constexpr int arguments[] = { 0, EQ << 5 | 8, NE << 5 | 7, LT << 5 | 2, LE << 5 | 10, GT << 5 | 4, GE << 5 | 12 };
        emit(location, COMPARE_OP, arguments[static_cast<int>(op)]);
    }

    void binary(Loc location, Operator op, int inplace = 0)
    {
        static constexpr int arguments[] = { 0, NB_ADD, NB_SUBTRACT, NB_MULTIPLY, NB_MATRIX_MULTIPLY, NB_TRUE_DIVIDE, NB_REMAINDER, NB_POWER, NB_LSHIFT, NB_RSHIFT, NB_OR, NB_XOR, NB_AND, NB_FLOOR_DIVIDE };
        emit(location, BINARY_OP, arguments[static_cast<int>(op)] + inplace);
    }

    // Leaves the result of the last comparison. Jumps to cleanup with an operand left on the stack.
    void comparisonChain(Compare& e, Label cleanup, bool keepResult)
    {
        auto isLiteral = [](Expr* operand) {
            if (operand->is<Tuple>())
                return std::ranges::all_of(operand->as<Tuple>().elts, &Node::is<Constant>);
            auto* constant = operand->tryAs<Constant>();
            return constant && constant->value != None && !constant->value.isBoolean() && constant->value != ellipsis();
        };
        Expr* left = e.left;
        for (ssize i = 0; i < e.ops.size(); left = e.comparators[i++]) {
            if ((e.ops[i] == CompareOperator::Is || e.ops[i] == CompareOperator::IsNot) && (isLiteral(left) || isLiteral(e.comparators[i]))) {
                warn(e, e.ops[i] == CompareOperator::Is ? "\"is\" with '%.200s' literal. Did you mean \"==\"?" : "\"is not\" with '%.200s' literal. Did you mean \"!=\"?",
                    inferType(isLiteral(left) ? left : e.comparators[i]));
                break;
            }
        }
        visit(e.left);
        for (ssize i = 0; i < e.ops.size() - 1; ++i) {
            visit(e.comparators[i]);
            emit(e, SWAP, 2);
            emit(e, COPY, 2);
            compare(e, e.ops[i]);
            if (keepResult)
                emit(e, COPY, 1);
            emit(e, TO_BOOL);
            emit(e, POP_JUMP_IF_FALSE, cleanup);
            if (keepResult)
                emit(e, POP_TOP);
        }
        visit(e.comparators.last());
        compare(e, e.ops.last());
    }

    void jumpIf(Expr* e, Label target, bool condition)
    {
        if (failed || (failed = !checkStack(" during compilation")))
            return;
        if (auto* unary = e->tryAs<UnaryOp>(); unary && unary->op == UnaryOperator::Not)
            return jumpIf(unary->operand, target, !condition);
        if (auto* boolean = e->tryAs<BoolOp>()) {
            bool isOr = boolean->op == BoolOperator::Or;
            Label shortCircuit = isOr == condition ? target : newLabel();
            for (ssize i = 0; i < boolean->values.size() - 1; ++i)
                jumpIf(boolean->values[i], shortCircuit, isOr);
            jumpIf(boolean->values.last(), target, condition);
            if (shortCircuit != target)
                bind(shortCircuit);
            return;
        }
        if (auto* conditional = e->tryAs<IfExp>())
            return ifElse(conditional->test, [&] { jumpIf(conditional->body, target, condition); }, [&] { jumpIf(conditional->orelse, target, condition); });
        Label cleanup = e->is<Compare>() && e->as<Compare>().ops.size() > 1 ? newLabel() : noLabel;
        cleanup == noLabel ? visit(e) : comparisonChain(e->as<Compare>(), cleanup, false);
        emit(*e, TO_BOOL);
        emit(*e, condition ? POP_JUMP_IF_TRUE : POP_JUMP_IF_FALSE, target);
        if (cleanup == noLabel)
            return;
        Label end = newLabel();
        emit(NOWHERE, JUMP_NO_INTERRUPT, end);
        bind(cleanup);
        emit(*e, POP_TOP);
        if (!condition)
            emit(NOWHERE, JUMP_NO_INTERRUPT, target);
        bind(end);
    }

    void ifElse(Expr* test, auto consequent, auto alternative)
    {
        Label end = newLabel(), otherwise = newLabel();
        jumpIf(test, otherwise, false);
        consequent();
        emit(NOWHERE, JUMP_NO_INTERRUPT, end);
        bind(otherwise);
        alternative();
        bind(end);
    }

    // Compound statements.

    void ifStatement(If& s)
    {
        if (!s.orelse.isEmpty())
            return ifElse(s.test, [&] { visit(s.body); }, [&] { visit(s.orelse); });
        Label end = newLabel();
        jumpIf(s.test, end, false);
        visit(s.body);
        bind(end);
    }

    void forStatement(For& s)
    {
        Label start = newLabel(), exhausted = newLabel(), end = newLabel();
        pushBlock({ FrameBlock::ForLoop, s, start, end });
        visit(s.iter);
        emit(*s.iter, GET_ITER, 0);
        bind(start);
        emit(*s.iter, FOR_ITER, exhausted);
        emit(*s.target, NOP);
        visit(s.target);
        visit(s.body);
        emit(NOWHERE, JUMP, start);
        endLoop(exhausted);
        popBlock();
        visit(s.orelse);
        bind(end);
    }

    void asyncForStatement(AsyncFor& s)
    {
        Label start = newLabel(), send = newLabel(), exhausted = newLabel(), end = newLabel();
        visit(s.iter);
        emit(*s.iter, GET_AITER);
        bind(start);
        pushBlock({ FrameBlock::AsyncForLoop, s, start, end });
        awaitNext(s, send, exhausted);
        emit(s, NOT_TAKEN);
        visit(s.target);
        visit(s.body);
        emit(NOWHERE, JUMP, start);
        popBlock();
        bind(exhausted);
        emit(*s.iter, END_ASYNC_FOR, send);
        visit(s.orelse);
        bind(end);
    }

    void whileStatement(While& s)
    {
        Label start = newLabel(), end = newLabel(), exhausted = newLabel();
        bind(start);
        pushBlock({ FrameBlock::WhileLoop, s, start, end });
        jumpIf(s.test, exhausted, false);
        visit(s.body);
        emit(NOWHERE, JUMP, start);
        popBlock();
        bind(exhausted);
        visit(s.orelse);
        bind(end);
    }

    void returnStatement(Return& s)
    {
        if (!u->block->isFunctionLike())
            return error(s, "'return' outside function");
        if (s.value && u->block->coroutine && u->block->generator)
            return error(s, "'return' with value in async generator");
        Location location = s;
        bool preserveTop = s.value && !s.value->is<Constant>();
        if (preserveTop)
            visit(s.value);
        else if (s.value)
            emit(location = *s.value, NOP);
        if (!s.value || s.value->lineno != s.lineno)
            emit(location = s, NOP);
        unwindAll(location, preserveTop, false);
        if (!preserveTop)
            loadConstant(location, s.value ? s.value->as<Constant>().value : None);
        emit(location, RETURN_VALUE);
    }

    void breakOrContinue(Stmt& s)
    {
        Location location = s;
        emit(location, NOP);
        auto loop = unwindAll(location, false, true);
        if (!loop)
            return error(s, s.is<Break>() ? "'break' outside loop" : "'continue' not properly in loop");
        if (s.is<Break>())
            unwind(location, *loop, false);
        emit(location, JUMP, s.is<Break>() ? loop->exit : loop->start);
    }

    void tryStatement(Try& s)
    {
        auto withHandlers = [&] { s.is<Try>() ? tryExcept(s) : tryExceptStar(s); };
        if (s.finalbody.isEmpty())
            return withHandlers();
        Label handler = newLabel(), exit = newLabel(), cleanup = newLabel();
        emit(s, SETUP_FINALLY, handler);
        pushBlock({ .type = FrameBlock::FinallyTry, .location = s, .finalBody = s.finalbody });
        s.handlers.isEmpty() ? visit(s.body) : withHandlers();
        emit(NOWHERE, POP_BLOCK);
        popBlock();
        visit(s.finalbody);
        emit(NOWHERE, JUMP_NO_INTERRUPT, exit);
        enterHandler(NOWHERE, handler, cleanup);
        visitInBlock({ FrameBlock::FinallyEnd, NOWHERE }, s.finalbody);
        emit(NOWHERE, RERAISE, 0);
        popExceptAndReraise(cleanup);
        bind(exit);
    }

    void tryExcept(Try& s)
    {
        Label except = newLabel(), end = newLabel(), cleanup = newLabel();
        emit(s, SETUP_FINALLY, except);
        visitInBlock({ FrameBlock::TryExcept, s }, s.body);
        emit(NOWHERE, POP_BLOCK);
        visit(s.orelse);
        emit(NOWHERE, JUMP_NO_INTERRUPT, end);
        enterHandler(NOWHERE, except, cleanup);
        pushBlock({ FrameBlock::ExceptionHandler, s });
        for (auto& node : s.handlers) {
            auto& handler = node->as<ExceptHandler>();
            if (!handler.type && &node != &s.handlers.last())
                error(handler, "default 'except:' must be last");
            Label next = newLabel(), clearAndReraise = newLabel();
            if (handler.type) {
                visit(handler.type);
                emit(handler, CHECK_EXC_MATCH);
                emit(handler, POP_JUMP_IF_FALSE, next);
            }
            if (handler.name) {
                name(handler, handler.name, Store);
                emit(handler, SETUP_CLEANUP, clearAndReraise);
            } else
                emit(handler, POP_TOP);
            visitInBlock({ .type = FrameBlock::HandlerCleanup, .location = handler, .name = handler.name }, handler.body);
            if (handler.name)
                emit(NOWHERE, POP_BLOCK);
            leaveHandler(NOWHERE);
            clearName(NOWHERE, handler.name);
            emit(NOWHERE, JUMP_NO_INTERRUPT, end);
            if (handler.name) {
                bind(clearAndReraise);
                clearName(NOWHERE, handler.name);
                emit(NOWHERE, RERAISE, 1);
            }
            bind(next);
        }
        popBlock();
        emit(NOWHERE, RERAISE, 0);
        popExceptAndReraise(cleanup);
        bind(end);
    }

    void tryExceptStar(Try& s)
    {
        Label except = newLabel(), orelse = newLabel(), end = newLabel(), cleanup = newLabel(), reraiseStar = newLabel(), reraise = newLabel();
        emit(s, SETUP_FINALLY, except);
        visitInBlock({ FrameBlock::TryExcept, s }, s.body);
        emit(NOWHERE, POP_BLOCK);
        emit(NOWHERE, JUMP_NO_INTERRUPT, orelse);
        enterHandler(NOWHERE, except, cleanup);
        pushBlock({ FrameBlock::ExceptionGroupHandler, s });
        for (auto& node : s.handlers) {
            auto& handler = node->as<ExceptHandler>();
            Label handled = newLabel(), next = newLabel(), noMatch = newLabel(), raised = newLabel();
            if (&node == s.handlers.begin()) {
                emit(handler, BUILD_LIST, 0);
                emit(handler, COPY, 2);
            }
            if (handler.type) {
                visit(handler.type);
                emit(handler, CHECK_EG_MATCH);
                emit(handler, COPY, 1);
                emit(handler, POP_JUMP_IF_NONE, noMatch);
            }
            handler.name ? name(handler, handler.name, Store) : emit(handler, POP_TOP);
            emit(handler, SETUP_CLEANUP, raised);
            visitInBlock({ .type = FrameBlock::HandlerCleanup, .location = handler, .name = handler.name }, handler.body);
            emit(NOWHERE, POP_BLOCK);
            clearName(NOWHERE, handler.name);
            emit(NOWHERE, JUMP_NO_INTERRUPT, handled);
            bind(raised);
            clearName(NOWHERE, handler.name);
            emit(NOWHERE, LIST_APPEND, 3);
            emit(NOWHERE, POP_TOP);
            emit(NOWHERE, JUMP_NO_INTERRUPT, next);
            bind(handled);
            emit(NOWHERE, NOP);
            emit(NOWHERE, JUMP_NO_INTERRUPT, next);
            bind(noMatch);
            emit(handler, POP_TOP);
            bind(next);
        }
        emit(NOWHERE, LIST_APPEND, 1);
        emit(NOWHERE, JUMP_NO_INTERRUPT, reraiseStar);
        popBlock();
        bind(reraiseStar);
        emit(NOWHERE, CALL_INTRINSIC_2, INTRINSIC_PREP_RERAISE_STAR);
        emit(NOWHERE, COPY, 1);
        emit(NOWHERE, POP_JUMP_IF_NOT_NONE, reraise);
        emit(NOWHERE, POP_TOP);
        leaveHandler(NOWHERE);
        emit(NOWHERE, JUMP_NO_INTERRUPT, end);
        bind(reraise);
        emit(NOWHERE, POP_BLOCK);
        emit(NOWHERE, SWAP, 2);
        emit(NOWHERE, POP_EXCEPT);
        emit(NOWHERE, RERAISE, 0);
        popExceptAndReraise(cleanup);
        bind(orelse);
        visit(s.orelse);
        bind(end);
    }

    void withStatement(With& s, ssize position = 0)
    {
        if (position == s.items.size() || failed)
            return visit(s.body);
        bool isAsync = s.is<AsyncWith>();
        WithItem* item = s.items[position];
        Loc location = *item->context_expr;
        Label handler = newLabel(), exit = newLabel(), cleanup = newLabel(), suppress = newLabel();
        visit(item->context_expr);
        emit(location, COPY, 1);
        emit(location, LOAD_SPECIAL, isAsync ? SPECIAL___AEXIT__ : SPECIAL___EXIT__);
        emit(location, SWAP, 2);
        emit(location, SWAP, 3);
        emit(location, LOAD_SPECIAL, isAsync ? SPECIAL___AENTER__ : SPECIAL___ENTER__);
        emit(location, CALL, 0);
        if (isAsync)
            await(location, 1);
        emit(location, SETUP_WITH, handler);
        pushBlock({ isAsync ? FrameBlock::AsyncWith : FrameBlock::With, location });
        item->optional_vars ? visit(item->optional_vars) : emit(location, POP_TOP);
        withStatement(s, position + 1);
        popBlock();
        emit(isAsync ? location : NOWHERE, POP_BLOCK);
        callExitWithNones(location, isAsync);
        emit(location, JUMP, exit);

        enterHandler(location, handler, cleanup);
        emit(location, WITH_EXCEPT_START);
        if (isAsync)
            await(location, 2);
        emit(NOWHERE, TO_BOOL);
        emit(NOWHERE, POP_JUMP_IF_TRUE, suppress);
        emit(NOWHERE, RERAISE, 2);
        bind(suppress);
        emit(NOWHERE, POP_TOP);
        leaveHandler(NOWHERE);
        for (int i = 0; i < 3; ++i)
            emit(NOWHERE, POP_TOP);
        emit(NOWHERE, JUMP_NO_INTERRUPT, exit);
        popExceptAndReraise(cleanup);
        bind(exit);
    }

    // Simple statements.

    void importName(Loc location, JSString* id, bool isLazy, bool isStar = false)
    {
        bool atModuleLevel = u->scopeType == ScopeType::Module;
        if (isLazy && (isStar || !atModuleLevel))
            error(location, isStar ? "cannot lazy import *" : "lazy imports only allowed in module scope");
        bool inTry = std::ranges::any_of(u->frameBlocks, [](auto& block) { return block.type >= FrameBlock::TryExcept && block.type <= FrameBlock::HandlerCleanup; });
        emitName(location, IMPORT_NAME, u->names, id, 2, isLazy ? 1 : inTry || !atModuleLevel || isStar ? 2 : 0);
    }

    void importStatement(Import& s)
    {
        for (Alias* alias : s.names) {
            loadConstant(s, jsNumber(0));
            loadConstant(s, None);
            importName(s, alias->name, s.is_lazy);
            StringView path = view(alias->name);
            size_t dot = path.find('.');
            if (dot == notFound || !alias->asname) {
                name(s, alias->asname ? alias->asname : keepName(path.left(dot)), Store);
                continue;
            }
            while (dot != notFound) {
                path = path.substring(dot + 1);
                dot = path.find('.');
                emit(s, IMPORT_FROM, u->names.indexOf(keepName(path.left(dot))));
                dot == notFound ? name(s, alias->asname, Store) : emit(s, SWAP, 2);
                emit(s, POP_TOP);
            }
        }
    }

    void importFrom(ImportFrom& s)
    {
        loadConstant(s, jsNumber(s.level));
        loadNames(s, s.names, &Alias::name);
        bool isStar = view(s.names[0]->name).startsWith('*');
        importName(s, s.module ? s.module : emptyStr(), s.is_lazy, isStar);
        if (isStar) {
            emit(s, CALL_INTRINSIC_1, INTRINSIC_IMPORT_STAR);
            return emit(NOWHERE, POP_TOP);
        }
        for (Alias* alias : s.names) {
            emitName(s, IMPORT_FROM, u->names, alias->name);
            name(s, alias->asname ? alias->asname : alias->name, Store);
        }
        emit(s, POP_TOP);
    }

    void assertStatement(Assert& s)
    {
        auto* constant = s.test->tryAs<Constant>();
        if (constant ? isTuple(constant->value) && asTuple(constant->value)->size() : s.test->is<Tuple>() && s.test->as<Tuple>().elts.size())
            warn(s, "assertion is always true, perhaps remove parentheses?");
        if (optimize)
            return;
        Label end = newLabel();
        jumpIf(s.test, end, true);
        emit(s, LOAD_COMMON_CONSTANT, CONSTANT_ASSERTIONERROR);
        if (s.msg) {
            visit(s.msg);
            emit(s, CALL, 0);
        }
        emit(*s.test, RAISE_VARARGS, 1);
        bind(end);
    }

    void augmentedAssignment(AugAssign& s)
    {
        auto operate = [&] {
            visit(s.value);
            binary(s, s.op, NB_INPLACE);
        };
        if (auto* target = s.target->tryAs<Name>()) {
            name(*target, target->id, Load);
            operate();
            name(*target, target->id, Store);
        } else if (auto* target = s.target->tryAs<Attribute>()) {
            Location location = startingAtAttribute(*target, *target);
            visit(target->value);
            emit(*target, COPY, 1);
            emitName(location, LOAD_ATTR, u->names, target->attr, 1);
            operate();
            emit(location, SWAP, 2);
            emitName(location, STORE_ATTR, u->names, target->attr);
        } else if (auto* target = s.target->tryAs<Subscript>()) {
            bool isSlice = isTwoPartSlice(target->slice);
            visit(target->value);
            isSlice ? sliceBounds(target->slice->as<Slice>()) : visit(target->slice);
            for (int i = 0; i < 2 + isSlice; ++i)
                emit(*target, COPY, 2 + isSlice);
            isSlice ? emit(*target, BINARY_SLICE) : emit(*target, BINARY_OP, NB_SUBSCR);
            operate();
            rotate(*target, 3 + isSlice);
            emit(*target, isSlice ? STORE_SLICE : STORE_SUBSCR);
        } else
            internalError("invalid node type (%d) for augmented assignment", static_cast<int>(s.target->kind));
    }

    void evaluateAndDiscard(Expr* e)
    {
        visit(e);
        emit(*e, POP_TOP);
    }

    void evaluateSubscriptAndDiscard(Expr* e)
    {
        if (!e->is<Slice>() && !e->is<Tuple>())
            return evaluateAndDiscard(e);
        forEachChild(e, [&](Node* child) {
            e->is<Slice>() ? evaluateAndDiscard(static_cast<Expr*>(child)) : evaluateSubscriptAndDiscard(static_cast<Expr*>(child));
            return true;
        });
    }

    void annotatedAssignment(AnnAssign& s)
    {
        if (s.value) {
            visit(s.value);
            visit(s.target);
        } else if (auto* target = s.target->tryAs<Attribute>())
            evaluateAndDiscard(target->value);
        else if (auto* target = s.target->tryAs<Subscript>()) {
            evaluateAndDiscard(target->value);
            evaluateSubscriptAndDiscard(target->slice);
        }
        if (!s.target->is<Name>() && !s.target->is<Attribute>() && !s.target->is<Subscript>())
            internalError("invalid node type (%d) for annotated assignment", static_cast<int>(s.target->kind));
        bool isClass = u->scopeType == ScopeType::Class;
        if (!s.target->is<Name>() || !s.simple || !(isClass || u->scopeType == ScopeType::Module))
            return;
        if (futureAnnotations()) {
            loadSourceText(s.annotation);
            emitName(s, LOAD_NAME, u->names, ID(__annotations__));
            loadConstant(s, mangled(s.target->as<Name>().id));
            return emit(s, STORE_SUBSCR);
        }
        int index = !isClass || u->inConditionalBlock ? u->nextConditionalAnnotation++ : -1;
        u->deferredAnnotations.append({ &s, index });
        if (index == -1)
            return;
        emitName(s, isClass ? LOAD_DEREF : LOAD_NAME, isClass ? u->cellvars : u->names, ID(__conditional_annotations__));
        loadConstant(s, jsNumber(index));
        emit(s, SET_ADD, 1);
        emit(s, POP_TOP);
    }

    void conditionalStatement(Stmt* s)
    {
        SetForScope conditional(u->inConditionalBlock, true);
        switch (s->kind) {
        case Kind::For: return forStatement(s->as<For>());
        case Kind::AsyncFor: return asyncForStatement(s->as<AsyncFor>());
        case Kind::While: return whileStatement(s->as<While>());
        case Kind::If: return ifStatement(s->as<If>());
        case Kind::Match: return matchStatement(s->as<Match>());
        case Kind::Try:
        case Kind::TryStar: return tryStatement(viewAs<Try>(s));
        default: return withStatement(viewAs<With>(s));
        }
    }

    void visit(Stmt* s)
    {
        if (failed || (failed = !checkStack(" during compilation")))
            return;
        switch (s->kind) {
        case Kind::FunctionDef:
        case Kind::AsyncFunctionDef: return functionDefinition(viewAs<FunctionDef>(s));
        case Kind::ClassDef: return classDefinition(s->as<ClassDef>());
        case Kind::TypeAlias: return typeAlias(s->as<TypeAlias>());
        case Kind::Return: return returnStatement(s->as<Return>());
        case Kind::Delete: return visit(s->as<Delete>().targets);
        case Kind::AugAssign: return augmentedAssignment(s->as<AugAssign>());
        case Kind::AnnAssign: return annotatedAssignment(s->as<AnnAssign>());
        case Kind::Assert: return assertStatement(s->as<Assert>());
        case Kind::Import: return importStatement(s->as<Import>());
        case Kind::ImportFrom: return importFrom(s->as<ImportFrom>());
        case Kind::Global:
        case Kind::Nonlocal: return;
        case Kind::Pass: return emit(*s, NOP);
        case Kind::Break:
        case Kind::Continue: return breakOrContinue(*s);
        case Kind::Assign: {
            auto targets = s->as<Assign>().targets;
            visit(s->as<Assign>().value);
            for (auto& target : targets) {
                if (&target != &targets.last())
                    emit(*s, COPY, 1);
                visit(target);
            }
            return;
        }
        case Kind::Raise: {
            auto& raise = s->as<Raise>();
            if (raise.exc)
                visit(raise.exc);
            if (raise.cause)
                visit(raise.cause);
            return emit(raise, RAISE_VARARGS, !!raise.exc + !!raise.cause);
        }
        case Kind::ExprStmt: {
            bool print = interactive && units.size() == 1;
            if (!print && s->as<ExprStmt>().value->is<Constant>())
                return emit(*s, NOP);
            visit(s->as<ExprStmt>().value);
            if (print)
                emit(*s, CALL_INTRINSIC_1, INTRINSIC_PRINT);
            return emit(NOWHERE, POP_TOP);
        }
        default:
            return conditionalStatement(s);
        }
    }

    // Displays.

    void buildSequence(Loc location, Seq<Expr*> items, Op kind, int pushed = 0, JSString* injected = nullptr)
    {
        bool built = items.size() + pushed + !!injected > stackUseGuideline;
        bool isSet = kind == BUILD_SET;
        if (built)
            emit(location, isSet ? BUILD_SET : BUILD_LIST, pushed);
        auto add = [&] { built ? emit(location, isSet ? SET_ADD : LIST_APPEND, 1) : void(++pushed); };
        for (Expr* item : items) {
            if (!item->is<Starred>()) {
                visit(item);
                add();
                continue;
            }
            if (!std::exchange(built, true))
                emit(location, isSet ? BUILD_SET : BUILD_LIST, pushed);
            visit(item->as<Starred>().value);
            emit(location, isSet ? SET_UPDATE : LIST_EXTEND, 1);
        }
        if (injected) {
            name(location, injected, Load);
            add();
        }
        if (!built)
            emit(location, kind, pushed);
        else if (kind == BUILD_TUPLE)
            emit(location, CALL_INTRINSIC_1, INTRINSIC_LIST_TO_TUPLE);
    }

    template<typename T> void unpack(Loc location, Seq<T> targets, const char* what)
    {
        ssize star = std::ranges::find_if(targets, isStarred) - targets.begin();
        ssize after = targets.size() - star - 1;
        if (after < 0)
            return emit(location, UNPACK_SEQUENCE, targets.size());
        if (star >= 1 << 8 || after >= INT_MAX >> 8)
            error(location, "too many expressions in star-unpacking %s", what);
        if (std::ranges::count_if(targets, isStarred) > 1)
            error(location, "multiple starred expressions in %s", what);
        emit(location, UNPACK_EX, star + (after << 8));
    }

    void listOrTuple(List& e)
    {
        if (e.ctx == Load)
            return buildSequence(e, e.elts, e.is<List>() ? BUILD_LIST : BUILD_TUPLE);
        if (e.ctx == Del)
            return visit(e.elts);
        unpack(e, e.elts, "assignment");
        for (Expr* target : e.elts)
            visit(target->is<Starred>() ? target->as<Starred>().value : target);
    }

    // For dict displays (DICT_UPDATE) and keyword arguments (DICT_MERGE).
    void buildMap(Loc location, ssize count, Op merge, auto hasKey, auto loadKey, auto valueAt)
    {
        bool haveDict = false;
        ssize begin = 0;
        auto flush = [&](ssize end) {
            if (begin == end)
                return;
            ssize size = end - begin;
            bool big = size * 2 > stackUseGuideline;
            Loc bigLocation = merge == DICT_MERGE ? NOWHERE : location;
            if (big)
                emit(bigLocation, BUILD_MAP, 0);
            for (; begin < end; ++begin) {
                loadKey(begin);
                visit(valueAt(begin));
                if (big)
                    emit(bigLocation, MAP_ADD, 1);
            }
            if (!big)
                emit(location, BUILD_MAP, size);
            if (std::exchange(haveDict, true))
                emit(location, merge, 1);
        };
        for (ssize i = 0; i < count; ++i) {
            if (hasKey(i)) {
                if (merge == DICT_UPDATE && (i - begin) * 2 > stackUseGuideline)
                    flush(i + 1);
                continue;
            }
            flush(i);
            if (!std::exchange(haveDict, true))
                emit(location, BUILD_MAP, 0);
            visit(valueAt(begin++));
            emit(location, merge, 1);
        }
        flush(count);
        if (!haveDict)
            emit(location, BUILD_MAP, 0);
    }

    int conversionCode(int conversion)
    {
        if (conversion != -1 && conversion != 's' && conversion != 'r' && conversion != 'a')
            internalError("Unrecognized conversion character %d", conversion);
        return conversion == 's' ? FVC_STR : conversion == 'r' ? FVC_REPR : conversion == 'a' ? FVC_ASCII : FVC_NONE;
    }

    void templateString(TemplateStr& e)
    {
        int strings = 0;
        int interpolations = 0;
        bool afterInterpolation = true;
        auto separate = [&] {
            if (afterInterpolation)
                loadConstant(e, emptyStr());
            strings += afterInterpolation;
        };
        for (Expr* value : e.values) {
            if (value->is<Interpolation>())
                separate();
            else {
                visit(value);
                ++strings;
            }
            afterInterpolation = value->is<Interpolation>();
        }
        separate();
        emit(e, BUILD_TUPLE, strings);
        for (Expr* value : e.values | std::views::filter(&Node::is<Interpolation>)) {
            visit(value);
            ++interpolations;
        }
        emit(e, BUILD_TUPLE, interpolations);
        emit(e, BUILD_TEMPLATE);
    }

    void joinedString(JoinedStr& e)
    {
        if (e.values.isEmpty())
            return loadConstant(e, emptyStr());
        if (e.values.size() <= stackUseGuideline) {
            visit(e.values);
            if (e.values.size() > 1)
                emit(e, BUILD_STRING, e.values.size());
            return;
        }
        loadConstant(e, emptyStr());
        emitName(e, LOAD_ATTR, u->names, ID(join), 1, 1);
        emit(e, BUILD_LIST, 0);
        for (Expr* value : e.values) {
            visit(value);
            emit(e, LIST_APPEND, 1);
        }
        emit(e, CALL, 1);
    }

    // Attributes, subscripts and calls.

    bool canOptimizeSuper(Attribute& e)
    {
        auto* call = e.value->tryAs<Call>();
        if (!call || !call->func->is<Name>() || call->func->as<Name>().id != ID(super) || e.attr == ID(__class__) || !call->keywords.isEmpty()
            || u->block->scope(ID(super)) != GlobalImplicit || symbols.top->scope(ID(super)) != Unresolved)
            return false;
        if (call->args.size() == 2)
            return !hasStarred(call->args);
        return call->args.isEmpty() && (u->argCount || u->positionalOnlyCount) && referenceType(ID(__class__)) == Free;
    }

    void loadAttribute(Attribute& e, bool isMethod)
    {
        if (!canOptimizeSuper(e)) {
            visit(e.value);
            return emitName(startingAtAttribute(e, e), LOAD_ATTR, u->names, e.attr, 1, isMethod);
        }
        auto& call = e.value->as<Call>();
        visit(call.func);
        visit(call.args);
        if (call.args.isEmpty()) {
            name(call, ID(__class__), Load);
            name(call, u->varnames.begin()->name, Load);
        }
        emitName(e, LOAD_SUPER_ATTR, u->names, e.attr, 2, call.args.size() | isMethod);
        emit(startingAtAttribute(e, e), NOP);
    }

    void attribute(Attribute& e)
    {
        if (e.ctx == Load)
            return loadAttribute(e, false);
        if (e.ctx == Store && e.value->is<Name>() && e.value->as<Name>().id == ID(self)) {
            for (size_t i = units.size() - 1; i--;) {
                if (units[i]->scopeType == ScopeType::Class) {
                    units[i]->staticAttributes.add(e.attr);
                    break;
                }
            }
        }
        visit(e.value);
        emitName(startingAtAttribute(e, e), e.ctx == Store ? STORE_ATTR : DELETE_ATTR, u->names, e.attr);
    }

    void sliceBounds(Slice& s)
    {
        visitOrNone(s.lower, s);
        visitOrNone(s.upper, s);
    }

    void slice(Slice& s)
    {
        auto value = [](Expr* e) { return e ? e->as<Constant>().value : None; };
        if (isConstantSlice(s))
            return loadConstant(s, newSlice(value(s.lower), value(s.upper), value(s.step)));
        sliceBounds(s);
        if (s.step)
            visit(s.step);
        emit(s, BUILD_SLICE, s.step ? 3 : 2);
    }

    void subscript(Subscript& e)
    {
        if (PyType* type = e.ctx == Load ? inferType(e.value) : nullptr; type && type != ty().dict) {
            PyType* indexType = inferType(e.slice);
            if (type != ty().str && type != ty().bytes && type != ty().tuple && type != ty().list)
                warn(*e.value, "'%.200s' object is not subscriptable; perhaps you missed a comma?", type);
            else if (indexType && indexType != ty().int_ && indexType != ty().bool_ && indexType != ty().slice)
                warn(*e.value, "%.200s indices must be integers or slices, not %.200s; perhaps you missed a comma?", type, indexType);
        }
        visit(e.value);
        if (e.ctx != Del && isTwoPartSlice(e.slice)) {
            sliceBounds(e.slice->as<Slice>());
            return emit(e, e.ctx == Load ? BINARY_SLICE : STORE_SLICE);
        }
        visit(e.slice);
        e.ctx == Load ? emit(e, BINARY_OP, NB_SUBSCR) : emit(e, e.ctx == Store ? STORE_SUBSCR : DELETE_SUBSCR);
    }

    // all(), any(), tuple(), list() and set() of a generator expression.
    void inlineBuiltinOfGenerator(Call& e, Label end)
    {
        if (!e.func->is<Name>() || e.args.size() != 1 || !e.keywords.isEmpty() || !e.args[0]->is<GeneratorExp>() || symbols.lookup(e.args[0])->coroutine)
            return;
        JSString* id = e.func->as<Name>().id;
        int builtin = id == ID(all) ? CONSTANT_BUILTIN_ALL : id == ID(any) ? CONSTANT_BUILTIN_ANY : id == ID(tuple) ? CONSTANT_BUILTIN_TUPLE
            : id == ID(list) ? CONSTANT_BUILTIN_LIST : id == ID(set) ? CONSTANT_BUILTIN_SET : -1;
        if (builtin == -1)
            return;
        bool isAll = builtin == CONSTANT_BUILTIN_ALL;
        bool collects = !isAll && builtin != CONSTANT_BUILTIN_ANY;
        Loc location = *e.func;
        Label skip = newLabel(), loop = newLabel(), exhausted = newLabel();
        emit(location, COPY, 1);
        emit(location, LOAD_COMMON_CONSTANT, builtin);
        emit(location, IS_OP, 0);
        emit(location, POP_JUMP_IF_FALSE, skip);
        emit(location, POP_TOP);
        if (collects)
            emit(location, builtin == CONSTANT_BUILTIN_SET ? BUILD_SET : BUILD_LIST, 0);
        visit(e.args[0]);
        emit(location, PUSH_NULL);
        bind(loop);
        emit(location, FOR_ITER, exhausted);
        collects ? emit(location, builtin == CONSTANT_BUILTIN_SET ? SET_ADD : LIST_APPEND, 3) : emit(location, TO_BOOL);
        emit(location, collects ? JUMP : isAll ? POP_JUMP_IF_TRUE : POP_JUMP_IF_FALSE, loop);
        emit(NOWHERE, POP_ITER);
        if (!collects)
            loadConstant(location, jsBoolean(!isAll));
        emit(location, JUMP, end);
        endLoop(exhausted);
        if (builtin == CONSTANT_BUILTIN_TUPLE)
            emit(location, CALL_INTRINSIC_1, INTRINSIC_LIST_TO_TUPLE);
        else if (!collects)
            loadConstant(location, jsBoolean(isAll));
        emit(location, JUMP, end);
        bind(skip);
    }

    void validateKeywords(Seq<Keyword*> keywords)
    {
        for (ssize i = 0; i < keywords.size(); ++i) {
            for (ssize j = i + 1; keywords[i]->arg && j < keywords.size(); ++j) {
                if (keywords[i]->arg == keywords[j]->arg)
                    return error(*keywords[j], "keyword argument repeated: %U", keywords[i]->arg);
            }
        }
    }

    void finishSimpleCall(Loc namesLocation, Loc location, ssize positional, Seq<Keyword*> keywords)
    {
        for (Keyword* keyword : keywords)
            visit(keyword->value);
        if (!keywords.isEmpty())
            loadNames(namesLocation, keywords, &Keyword::arg);
        emit(location, keywords.isEmpty() ? CALL : CALL_KW, positional + keywords.size());
    }

    void callWith(Loc location, int pushed, Seq<Expr*> arguments, Seq<Keyword*> keywords, JSString* injected = nullptr)
    {
        validateKeywords(keywords);
        if (arguments.size() + keywords.size() * 2 <= stackUseGuideline && !hasStarred(arguments) && !hasUnpackedKeywords(keywords)) {
            visit(arguments);
            if (injected)
                name(location, injected, Load);
            return finishSimpleCall(location, location, pushed + arguments.size() + !!injected, keywords);
        }
        if (!pushed && arguments.size() == 1 && arguments[0]->is<Starred>())
            visit(arguments[0]->as<Starred>().value);
        else
            buildSequence(location, arguments, BUILD_TUPLE, pushed, injected);
        if (keywords.isEmpty())
            emit(location, PUSH_NULL);
        else
            buildMap(location, keywords.size(), DICT_MERGE, [&](ssize i) { return keywords[i]->arg; }, [&](ssize i) { loadConstant(location, keywords[i]->arg); }, [&](ssize i) { return keywords[i]->value; });
        emit(location, CALL_FUNCTION_EX);
    }

    void call(Call& e)
    {
        validateKeywords(e.keywords);
        auto* method = e.func->tryAs<Attribute>();
        if (method && method->ctx == Load && !(method->value->is<Name>() && symbols.top->symbols.get(method->value->as<Name>().id) & DefImport)
            && e.args.size() + e.keywords.size() + !e.keywords.isEmpty() < stackUseGuideline && !hasStarred(e.args) && !hasUnpackedKeywords(e.keywords)) {
            loadAttribute(*method, true);
            visit(e.args);
            return finishSimpleCall(startingAtAttribute(*method, *method), startingAtAttribute(e, *method), e.args.size(), e.keywords);
        }
        if (PyType* type = inferType(e.func); type && !e.func->is<Lambda>())
            warn(*e.func, "'%.200s' object is not callable; perhaps you missed a comma?", type);
        Label end = newLabel();
        visit(e.func);
        inlineBuiltinOfGenerator(e, end);
        emit(*e.func, PUSH_NULL);
        callWith(e, 0, e.args, e.keywords);
        bind(end);
    }

    // Comprehensions.

    enum IterablePosition { IterableInLocal, IterableOnStack, IteratorOnStack };

    Location comprehensionElement(Expr& e, Expr* element, Expr* value, int depth)
    {
        Location location = *element;
        bool unpacks = element->is<Starred>() && !e.is<DictComp>();
        visit(unpacks ? element->as<Starred>().value : element);
        if (value) {
            visit(value);
            location.end_lineno = value->end_lineno;
            location.end_col_offset = value->end_col_offset;
        }
        if (!e.is<GeneratorExp>()) {
            emit(location, e.is<ListComp>() ? (unpacks ? LIST_EXTEND : LIST_APPEND) : e.is<SetComp>() ? (unpacks ? SET_UPDATE : SET_ADD) : value ? MAP_ADD : DICT_UPDATE, depth + 1);
            return location;
        }
        Label start = newLabel(), exhausted = newLabel();
        if (unpacks) {
            emit(location, GET_ITER, 0);
            bind(start);
            emit(location, FOR_ITER, exhausted);
        }
        yield(location);
        emit(location, POP_TOP);
        if (unpacks) {
            emit(NOWHERE, JUMP, start);
            endLoop(exhausted);
        }
        return location;
    }

    void comprehensionLoop(Expr& e, Seq<Comprehension*> generators, ssize index, int depth, Expr* element, Expr* value, IterablePosition position)
    {
        Comprehension* generator = generators[index];
        Expr* iterable = generator->iter;
        Label start = newLabel(), send = newLabel(), next = newLabel(), exhausted = newLabel();
        // `for y in [f(x)]` is an assignment.
        bool loops = !index || generator->is_async || !(iterable->is<List>() || iterable->is<Tuple>()) || viewAs<List>(iterable).elts.size() != 1 || hasStarred(viewAs<List>(iterable).elts);
        if (position == IterableInLocal)
            index ? visit(loops ? iterable : viewAs<List>(iterable).elts[0]) : emit(e, LOAD_FAST, 0);
        if (loops) {
            if (position != IteratorOnStack) {
                emit(*iterable, generator->is_async ? GET_AITER : GET_ITER);
                depth += !generator->is_async;
            }
            bind(start);
            ++depth;
            if (generator->is_async) {
                pushBlock({ FrameBlock::Other, e });
                awaitNext(e, send, exhausted);
            } else
                emit(*iterable, FOR_ITER, exhausted);
        }
        visit(generator->target);
        for (Expr* condition : generator->ifs)
            jumpIf(condition, next, false);
        Location location = *element;
        if (index + 1 == generators.size())
            location = comprehensionElement(e, element, value, depth);
        else if (!failed && !(failed = !checkStack(" during compilation")))
            comprehensionLoop(e, generators, index + 1, depth, element, value, IterableInLocal);
        bind(next);
        if (!loops)
            return;
        emit(location, JUMP, start);
        if (!generator->is_async)
            return endLoop(exhausted);
        popBlock();
        bind(exhausted);
        emit(e, END_ASYNC_FOR, send);
    }

    void inlinedComprehension(Expr& e, Block* block, Op build, auto loop)
    {
        bool inClassBody = u->block->type == Block::Class && !u->inlinedComprehensionDepth;
        SetForScope depth(u->inlinedComprehensionDepth, u->inlinedComprehensionDepth + 1);
        NameMap shadowedSymbols;
        Vector<JSString*, 4> hidden;
        Vector<JSString*, 4> saved;
        for (auto [id, symbol] : block->symbols) {
            Scope scope = scopeOf(symbol);
            Scope outerScope = u->block->scope(id);
            if ((scope != outerScope && scope != Free && !(scope == Cell && outerScope == Free)) || inClassBody)
                shadowedSymbols.add(id, std::exchange(u->block->symbols.add(id), symbol));
            bool isLocal = symbol & DefLocal && !(symbol & DefNonlocal);
            if ((isLocal || inClassBody) && !u->block->isFunctionLike() && !std::exchange(u->hiddenFast.add(id), true))
                hidden.append(id);
            if (!isLocal)
                continue;
            emitName(e, LOAD_FAST_AND_CLEAR, u->varnames, id);
            if (scope == Cell)
                emitName(e, MAKE_CELL, u->block->scope(id) == Free ? u->freevars : u->cellvars, id);
            saved.append(id);
        }
        Label cleanup = newLabel(), end = newLabel();
        if (!saved.isEmpty()) {
            emit(e, SWAP, saved.size() + 1);
            pushBlock({ FrameBlock::Other, e });
            emit(e, SETUP_FINALLY, cleanup);
        }
        emit(e, build, 0);
        emit(e, SWAP, 2);
        loop(IterableOnStack);
        if (!saved.isEmpty()) {
            auto restore = [&] {
                emit(e, SWAP, saved.size() + 1);
                for (JSString* id : saved | std::views::reverse)
                    emitName(e, STORE_FAST_MAYBE_NULL, u->varnames, id);
            };
            emit(NOWHERE, POP_BLOCK);
            popBlock();
            emit(NOWHERE, JUMP_NO_INTERRUPT, end);
            bind(cleanup);
            emit(NOWHERE, SWAP, 2);
            emit(NOWHERE, POP_TOP);
            restore();
            emit(NOWHERE, RERAISE, 0);
            bind(end);
            restore();
        }
        for (auto [id, symbol] : shadowedSymbols)
            u->block->symbols.add(id) = symbol;
        for (JSString* id : hidden)
            u->hiddenFast.add(id) = false;
    }

    void comprehension(Expr& e, Seq<Comprehension*> generators, Expr* element, Expr* value = nullptr)
    {
        Block* block = symbols.lookup(&e);
        Expr* iterable = generators[0]->iter;
        Op build = e.is<ListComp>() ? BUILD_LIST : e.is<SetComp>() ? BUILD_SET : BUILD_MAP;
        auto loop = [&](IterablePosition position) { comprehensionLoop(e, generators, 0, 0, element, value, position); };
        if (block->inlined) {
            visit(iterable);
            return inlinedComprehension(e, block, build, loop);
        }
        enterScope(block->name, ScopeType::Comprehension, &e, e.lineno);
        u->argCount = 1;
        if (e.is<GeneratorExp>()) {
            insert(0, NOWHERE, RESUME, RESUME_AT_GEN_EXPR_START);
            insert(1, *iterable, LOAD_FAST, 0);
            insert(2, *iterable, generators[0]->is_async ? GET_AITER : GET_ITER);
            loop(IteratorOnStack);
            wrapInStopIterationHandler();
        } else {
            emit(e, build, 0);
            loop(IterableInLocal);
            emit(e, RETURN_VALUE);
        }
        makeClosure(e, exitScope(true));
        visit(iterable);
        emit(e, CALL, 0);
        if (block->coroutine && !e.is<GeneratorExp>())
            await(e, 0);
    }

    void visit(Expr* e)
    {
        if (failed || (failed = !checkStack(" during compilation")))
            return;
        switch (e->kind) {
        case Kind::Name: return name(*e, e->as<Name>().id, e->as<Name>().ctx);
        case Kind::Constant: return loadConstant(*e, e->as<Constant>().value);
        case Kind::Attribute: return attribute(e->as<Attribute>());
        case Kind::Call: return call(e->as<Call>());
        case Kind::Subscript: return subscript(e->as<Subscript>());
        case Kind::Slice: return slice(e->as<Slice>());
        case Kind::List:
        case Kind::Tuple: return listOrTuple(viewAs<List>(e));
        case Kind::Set: return buildSequence(*e, e->as<Set>().elts, BUILD_SET);
        case Kind::Lambda: return lambda(e->as<Lambda>());
        case Kind::IfExp: return ifElse(e->as<IfExp>().test, [&] { visit(e->as<IfExp>().body); }, [&] { visit(e->as<IfExp>().orelse); });
        case Kind::JoinedStr: return joinedString(e->as<JoinedStr>());
        case Kind::TemplateStr: return templateString(e->as<TemplateStr>());
        case Kind::GeneratorExp:
        case Kind::ListComp:
        case Kind::SetComp: return comprehension(*e, viewAs<ListComp>(e).generators, viewAs<ListComp>(e).elt);
        case Kind::DictComp: return comprehension(*e, e->as<DictComp>().generators, e->as<DictComp>().key, e->as<DictComp>().value);
        case Kind::Starred: return error(*e, e->as<Starred>().ctx == Store ? "starred assignment target must be in a list or tuple" : "can't use starred expression here");
        case Kind::Dict: {
            auto& dict = e->as<Dict>();
            return buildMap(dict, dict.values.size(), DICT_UPDATE, [&](ssize i) { return dict.keys[i]; }, [&](ssize i) { visit(dict.keys[i]); }, [&](ssize i) { return dict.values[i]; });
        }
        case Kind::NamedExpr:
            visit(e->as<NamedExpr>().value);
            emit(*e, COPY, 1);
            return visit(e->as<NamedExpr>().target);
        case Kind::BoolOp: {
            Label end = newLabel();
            auto values = e->as<BoolOp>().values;
            for (ssize i = 0; i < values.size() - 1; ++i) {
                visit(values[i]);
                emit(*e, e->as<BoolOp>().op == BoolOperator::And ? JUMP_IF_FALSE : JUMP_IF_TRUE, end);
                emit(*e, POP_TOP);
            }
            visit(values.last());
            return bind(end);
        }
        case Kind::BinOp:
            visit(e->as<BinOp>().left);
            visit(e->as<BinOp>().right);
            return binary(*e, e->as<BinOp>().op);
        case Kind::UnaryOp: {
            auto op = e->as<UnaryOp>().op;
            visit(e->as<UnaryOp>().operand);
            if (op == UnaryOperator::UAdd)
                return emit(*e, CALL_INTRINSIC_1, INTRINSIC_UNARY_POSITIVE);
            if (op == UnaryOperator::Not)
                emit(*e, TO_BOOL);
            return emit(*e, op == UnaryOperator::Not ? UNARY_NOT : op == UnaryOperator::Invert ? UNARY_INVERT : UNARY_NEGATIVE);
        }
        case Kind::Compare: {
            if (e->as<Compare>().ops.size() == 1)
                return comparisonChain(e->as<Compare>(), noLabel, true);
            Label cleanup = newLabel(), end = newLabel();
            comparisonChain(e->as<Compare>(), cleanup, true);
            emit(NOWHERE, JUMP_NO_INTERRUPT, end);
            bind(cleanup);
            emit(*e, SWAP, 2);
            emit(*e, POP_TOP);
            return bind(end);
        }
        case Kind::Yield:
            if (!u->block->isFunctionLike())
                return error(*e, "'yield' outside function");
            visitOrNone(e->as<Yield>().value, *e);
            return yield(*e);
        case Kind::YieldFrom:
            if (!u->block->isFunctionLike())
                return error(*e, "'yield from' outside function");
            if (u->scopeType == ScopeType::AsyncFunction)
                return error(*e, "'yield from' inside async function");
            visit(e->as<YieldFrom>().value);
            emit(*e, GET_ITER, 1);
            return yieldFrom(*e, RESUME_AFTER_YIELD_FROM);
        case Kind::Await:
            visit(e->as<Await>().value);
            return await(*e, 0);
        case Kind::FormattedValue: {
            auto& field = e->as<FormattedValue>();
            visit(field.value);
            if (int conversion = conversionCode(field.conversion))
                emit(field, CONVERT_VALUE, conversion);
            if (field.format_spec)
                visit(field.format_spec);
            return emit(field, field.format_spec ? FORMAT_WITH_SPEC : FORMAT_SIMPLE);
        }
        case Kind::Interpolation: {
            auto& field = e->as<Interpolation>();
            visit(field.value);
            loadConstant(field, field.str);
            if (field.format_spec)
                visit(field.format_spec);
            return emit(field, BUILD_INTERPOLATION, 2 | !!field.format_spec | conversionCode(field.conversion) << 2);
        }
        default:
            RELEASE_ASSERT_NOT_REACHED();
        }
    }

    // Patterns. Captured values wait on the stack, under the onTop working values, until the whole pattern has matched.

    Label failPop(PatternContext& pc, size_t count)
    {
        while (pc.failPop.size() <= count)
            pc.failPop.append(newLabel());
        return pc.failPop[count];
    }
    void failUnless(Loc location, PatternContext& pc, Op op = POP_JUMP_IF_FALSE) { emit(location, op, failPop(pc, pc.onTop + pc.stores.size())); }

    void failIfNone(Loc location, PatternContext& pc)
    {
        emit(location, COPY, 1);
        loadConstant(location, None);
        emit(location, IS_OP, 1);
        failUnless(location, pc);
    }

    void failUnlessLength(Loc location, PatternContext& pc, CompareOperator op, int length)
    {
        emit(location, GET_LEN);
        loadConstant(location, jsNumber(length));
        compare(location, op);
        failUnless(location, pc);
    }

    void bindFailPops(Loc location, PatternContext& pc)
    {
        while (!pc.failPop.isEmpty()) {
            bind(pc.failPop.takeLast());
            if (!pc.failPop.isEmpty())
                emit(location, POP_TOP);
        }
    }

    void capture(Loc location, JSString* id, PatternContext& pc, int extraDepth = 0)
    {
        if (!id)
            return emit(location, POP_TOP);
        if (pc.stores.contains(id))
            error(location, "multiple assignments to name %R in pattern", id);
        rotate(location, pc.onTop + pc.stores.size() + 1 + extraDepth);
        pc.stores.append(id);
    }

    void subpattern(Pattern* p, PatternContext& pc)
    {
        SetForScope allow(pc.allowIrrefutable, true);
        pattern(p, pc);
    }

    void matchEach(Seq<Pattern*> patterns, PatternContext& pc)
    {
        for (Pattern* p : patterns) {
            --pc.onTop;
            subpattern(p, pc);
        }
    }

    void sequencePattern(MatchSequence& p, PatternContext& pc)
    {
        int size = p.patterns.size();
        int star = std::ranges::find_if(p.patterns, isStarred) - p.patterns.begin();
        if (std::ranges::count_if(p.patterns, isStarred) > 1)
            return error(p, "multiple starred names in sequence pattern");
        bool starIsWildcard = star < size && !p.patterns[star]->as<MatchStar>().name;
        ++pc.onTop;
        emit(p, MATCH_SEQUENCE);
        failUnless(p, pc);
        if (star == size)
            failUnlessLength(p, pc, CompareOperator::Eq, size);
        else if (size > 1)
            failUnlessLength(p, pc, CompareOperator::GtE, size - 1);
        if (!starIsWildcard && !std::ranges::all_of(p.patterns, isWildcard)) {
            unpack(p, p.patterns, "sequence pattern");
            pc.onTop += size - 1;
            return matchEach(p.patterns, pc);
        }
        for (int i = 0; i < size; ++i) {
            if (i == star || isWildcard(p.patterns[i]))
                continue;
            emit(p, COPY, 1);
            if (i > star)
                emit(p, GET_LEN);
            loadConstant(p, jsNumber(i < star ? i : size - i));
            if (i > star)
                binary(p, Operator::Sub);
            emit(p, BINARY_OP, NB_SUBSCR);
            subpattern(p.patterns[i], pc);
        }
        --pc.onTop;
        emit(p, POP_TOP);
    }

    void classPattern(MatchClass& p, PatternContext& pc)
    {
        for (ssize i = 0; i < p.kwd_attrs.size(); ++i) {
            for (ssize j = i + 1; j < p.kwd_attrs.size(); ++j) {
                if (p.kwd_attrs[i] == p.kwd_attrs[j])
                    return error(*p.kwd_patterns[j], "attribute name repeated in class pattern: %U", p.kwd_attrs[i]);
            }
        }
        visit(p.cls);
        loadNames(p, p.kwd_attrs, std::identity());
        emit(p, MATCH_CLASS, p.patterns.size());
        ++pc.onTop;
        failIfNone(p, pc);
        emit(p, UNPACK_SEQUENCE, p.patterns.size() + p.kwd_patterns.size());
        pc.onTop += p.patterns.size() + p.kwd_patterns.size() - 1;
        for (auto patterns : { p.patterns, p.kwd_patterns }) {
            for (Pattern* item : patterns) {
                --pc.onTop;
                isWildcard(item) ? emit(p, POP_TOP) : subpattern(item, pc);
            }
        }
    }

    void mappingPattern(MatchMapping& p, PatternContext& pc)
    {
        int size = p.keys.size();
        ++pc.onTop;
        emit(p, MATCH_MAPPING);
        failUnless(p, pc);
        if (!size && !p.rest) {
            --pc.onTop;
            return emit(p, POP_TOP);
        }
        if (size)
            failUnlessLength(p, pc, CompareOperator::GtE, size);
        PySet* seen = newSet();
        for (Expr* key : p.keys) {
            if (auto* constant = key->tryAs<Constant>()) {
                ssize before = seen->size();
                if (failed || (failed = !seen->add(constant->value)))
                    return;
                if (seen->size() == before)
                    return error(p, "mapping pattern checks duplicate key (%R)", constant->value);
            } else if (!key->is<Attribute>())
                return error(p, "mapping pattern keys may only match literals and attribute lookups");
            visit(key);
        }
        emit(p, BUILD_TUPLE, size);
        emit(p, MATCH_KEYS);
        pc.onTop += 2;
        failIfNone(p, pc);
        emit(p, UNPACK_SEQUENCE, size);
        pc.onTop += size - 1;
        matchEach(p.patterns, pc);
        pc.onTop -= 2;
        if (p.rest) {
            emit(p, BUILD_MAP, 0);
            emit(p, SWAP, 3);
            emit(p, DICT_UPDATE, 2);
            emit(p, UNPACK_SEQUENCE, size);
            for (; size; --size) {
                emit(p, COPY, 1 + size);
                emit(p, SWAP, 2);
                emit(p, DELETE_SUBSCR);
            }
        } else
            emit(p, POP_TOP);
        capture(p, p.rest, pc);
    }

    void orPattern(MatchOr& p, PatternContext& pc)
    {
        Label end = newLabel();
        Vector<JSString*, 4> control;
        for (auto& alternative : p.patterns) {
            PatternContext inner;
            inner.allowIrrefutable = &alternative == &p.patterns.last() && pc.allowIrrefutable;
            emit(*alternative, COPY, 1);
            pattern(alternative, inner);
            if (&alternative == p.patterns.begin())
                control = inner.stores;
            if (!std::ranges::is_permutation(control, inner.stores))
                error(p, "alternative patterns bind different names");
            if (failed)
                return;
            for (size_t wanted = control.size(); wanted--;) {
                size_t actual = inner.stores.find(control[wanted]);
                if (actual == wanted)
                    continue;
                std::rotate(inner.stores.begin(), inner.stores.begin() + actual + 1, inner.stores.begin() + wanted + 1);
                for (size_t i = 0; i <= actual; ++i)
                    rotate(*alternative, wanted + 1);
            }
            emit(*alternative, JUMP, end);
            bindFailPops(*alternative, inner);
        }
        emit(p, POP_TOP);
        failUnless(p, pc, JUMP);
        bind(end);
        for (size_t i = 0; i < control.size(); ++i)
            capture(p, control[i], pc, control.size() - i);
        emit(p, POP_TOP);
    }

    void pattern(Pattern* p, PatternContext& pc)
    {
        if (failed || (failed = !checkStack(" during compilation")))
            return;
        switch (p->kind) {
        case Kind::MatchSequence: return sequencePattern(p->as<MatchSequence>(), pc);
        case Kind::MatchMapping: return mappingPattern(p->as<MatchMapping>(), pc);
        case Kind::MatchClass: return classPattern(p->as<MatchClass>(), pc);
        case Kind::MatchOr: return orPattern(p->as<MatchOr>(), pc);
        case Kind::MatchStar: return capture(*p, p->as<MatchStar>().name, pc);
        case Kind::MatchValue: {
            Expr* value = p->as<MatchValue>().value;
            if (!value->is<Constant>() && !value->is<Attribute>())
                return error(*p, "patterns may only match literals and attribute lookups");
            visit(value);
            compare(*p, CompareOperator::Eq);
            emit(*p, TO_BOOL);
            return failUnless(*p, pc);
        }
        case Kind::MatchSingleton:
            loadConstant(*p, p->as<MatchSingleton>().value);
            emit(*p, IS_OP, 0);
            return failUnless(*p, pc);
        default: {
            auto& as = p->as<MatchAs>();
            if (as.pattern) {
                SetForScope subject(pc.onTop, pc.onTop + 1);
                emit(as, COPY, 1);
                pattern(as.pattern, pc);
            } else if (!pc.allowIrrefutable)
                return as.name ? error(as, "name capture %R makes remaining patterns unreachable", as.name) : error(as, "wildcard makes remaining patterns unreachable");
            return capture(as, as.name, pc);
        }
        }
    }

    void matchStatement(Match& s)
    {
        visit(s.subject);
        Label end = newLabel();
        bool hasDefault = s.cases.size() > 1 && isWildcard(s.cases.last()->pattern);
        ssize tested = s.cases.size() - hasDefault;
        for (ssize i = 0; i < tested; ++i) {
            MatchCase* m = s.cases[i];
            if (i != tested - 1)
                emit(*m->pattern, COPY, 1);
            PatternContext pc;
            pc.allowIrrefutable = m->guard || i == s.cases.size() - 1;
            pattern(m->pattern, pc);
            for (JSString* id : pc.stores)
                name(*m->pattern, id, Store);
            if (m->guard)
                jumpIf(m->guard, failPop(pc, 0), false);
            if (i != tested - 1)
                emit(nextLocation, POP_TOP);
            visit(m->body);
            emit(NOWHERE, JUMP, end);
            bindFailPops(*m->pattern, pc);
        }
        if (hasDefault) {
            MatchCase* m = s.cases.last();
            emit(*m->pattern, NOP);
            if (m->guard)
                jumpIf(m->guard, end, false);
            visit(m->body);
        }
        bind(end);
    }

    PyCode* generate(Root* root)
    {
        enterScope(STR("<module>"), ScopeType::Module, root, 1);
        if (auto* expression = root->tryAs<Expression>()) {
            visit(expression->body);
            return exitScope(false);
        }
        interactive = root->is<Interactive>();
        auto statements = viewAs<Interactive>(root).body;
        Location start = statements.isEmpty() ? onLine(1) : static_cast<Location&>(*statements[0]);
        if (u->block->hasConditionalAnnotations) {
            emit(start, BUILD_SET, 0);
            emitName(start, STORE_NAME, u->names, ID(__conditional_annotations__));
        }
        body(start, statements);
        return exitScope(true);
    }
};

} // namespace

PyCode* compile(Root* root, Arena& arena, JSValue filename, int& flags, int optimize, JSValue module, PyTuple* stages)
{
    FutureFeatures future = TRY(futureFeatures(root, filename));
    flags = future.flags |= flags;
    TRY(preprocess(root, arena, filename, optimize, flags, false, true, module));
    SymbolTable symbols;
    TRY(symbols.build(root, arena, filename, future));
    CodeGenerator generator { arena, symbols, filename, module, flags, optimize, stages ? as<PyInstructionSequence>(stages->at(0)) : nullptr };
    PyCode* code = TRY(generator.generate(root));
    return stages && asDict(stages->at(1))->set(ID(consts), generator.constantsOfLastUnit), code;
}

} // namespace AST

EXPORT(_PyCompile_CodeGen, +[](JSValue tree, JSString* filename, CompilerFlags* given, int optimize, int mode) -> PyTuple* {
    AST::Arena arena;
    AST::Root* root = TRY(AST::fromObject(tree, arena, "xvi"[mode]));
    PyTuple* stages = tupleOf(PyInstructionSequence::create(), newDict());
    for (JSString* name : { ID(argcount), ID(posonlyargcount), ID(kwonlyargcount) })
        asDict(stages->at(1))->set(name, pyInt(0));
    int flags = given ? given->bits : 0;
    return AST::validate(root) && AST::compile(root, arena, filename, flags, optimize, { }, stages) ? stages : nullptr;
})

} // namespace JSC::Py
