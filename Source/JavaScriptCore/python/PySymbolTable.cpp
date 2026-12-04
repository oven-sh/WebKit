#include "config.h"
#define PY_AST_DEFINE_TABLES
#include "PySymbolTable.h"

#include "PyInlines.h"
#include <wtf/SetForScope.h>

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py {

Failure raiseSyntaxError(JSString* message, JSValue filename, const AST::Location& location)
{
    return raiseSyntaxError(message, filename, location.lineno, location.col_offset + 1, location.end_lineno, location.end_col_offset + 1);
}

static Failure withoutLocationInArgs(Failure) { return currentError()->args = currentError()->args->slice(0, 1), Failure { }; }

JSString* mangle(JSString* privateName, JSString* name)
{
    if (!privateName)
        return name;
    StringView characters = view(name);
    if (!characters.startsWith("__"_s) || characters.endsWith("__"_s) || characters.contains('.'))
        return name;
    StringView owner = view(privateName);
    size_t start = owner.find([](char16_t c) { return c != '_'; });
    return start == notFound ? name : intern(makeString('_', owner.substring(start), characters));
}

JSString* maybeMangle(AST::Arena& arena, JSString* privateName, Block* block, JSString* name)
{
    if (block->mangledNames && !block->mangledNames->contains(name))
        return name;
    JSString* result = mangle(privateName, name);
    return result == name ? name : arena.keep(result);
}

namespace AST {
namespace {

#define ENTER_RECURSIVE() TRY(checkStack(" during compilation"))

struct SymbolTableBuilder {
    SymbolTable& table;
    Arena& arena;
    JSValue filename;
    const FutureFeatures& future;
    Vector<Block*, 16> stack { };
    Block* current { nullptr };
    JSString* privateName { nullptr };

    template<typename... Arguments> Failure error(const Location& location, const char* text, const Arguments&... arguments)
    {
        return withoutLocationInArgs(raiseSyntaxError(format(text, arguments...), filename, location));
    }

    Block* newBlock(JSString* name, Block::Type type, const void* key, const Location& location)
    {
        Block& block = table.blocks.alloc(Block { key, name, type, location });
        block.nested = current && (current->nested || current->isFunctionLike());
        block.method = current && current->type == Block::Class && type == Block::Function;
        table.blocksByKey.set(key, &block);
        return &block;
    }

    void enter(Block* block, bool addToChildren = true)
    {
        stack.append(block);
        Block* previous = std::exchange(current, block);
        if (!previous)
            return;
        block->comprehensionIterableDepth = previous->comprehensionIterableDepth;
        if (previous->mangledNames && block->type != Block::Class)
            block->mangledNames = previous->mangledNames;
        if (addToChildren && !(future.flags & CO_FUTURE_ANNOTATIONS && block->type == Block::Annotation))
            previous->children.append(block);
    }

    void enter(JSString* name, Block::Type type, const void* key, const Location& location)
    {
        enter(newBlock(name, type, key, location));
        if (type == Block::Annotation || type == Block::TypeVariable || type == Block::TypeAlias)
            define(STR(".format"), DefParam | Use, location);
    }

    void exit()
    {
        stack.removeLast();
        current = stack.last();
    }

    void seeClassScope(bool canSee)
    {
        current->canSeeClassScope = canSee;
        if (canSee)
            define(ID(__classdict__), Use, { });
    }

    int lookup(Block* block, JSString* name) { return block->symbols.get(maybeMangle(arena, privateName, block, name)); }

    bool defineIn(Block* block, JSString* name, int flag, const Location& location)
    {
        JSString* mangled = maybeMangle(arena, privateName, current, name);
        int& value = block->symbols.add(mangled);
        if (flag & value & DefParam)
            return error(location, "duplicate parameter '%U' in function definition", name);
        if (flag & value & DefTypeParam)
            return error(location, "duplicate type parameter '%U'", name);
        value |= flag;
        if (block->inComprehensionTarget) {
            if (value & (DefGlobal | DefNonlocal))
                return error(location, "comprehension inner loop cannot rebind assignment expression target '%U'", name);
            value |= DefComprehensionIterator;
        }
        if (flag & DefParam)
            block->varnames.append(mangled);
        else if (flag & DefGlobal)
            table.top->symbols.add(mangled) |= flag;
        return true;
    }

    bool checkName(JSString* name, const Location& location, Context context)
    {
        if (context != Context::Load && name == ID(__debug__))
            return error(location, context == Context::Store ? "cannot assign to __debug__" : "cannot delete __debug__");
        return true;
    }

    bool define(JSString* name, int flag, const Location& location, Context context = Context::Store)
    {
        if (flag & DefBound)
            TRY(checkName(name, location, context));
        if (flag & DefTypeParam && current->mangledNames)
            current->mangledNames->add(name);
        return defineIn(current, name, flag, location);
    }

    bool declare(JSString* name, int flag, const Location& location)
    {
        TRY(define(name, flag, location));
        current->directives.append({ maybeMangle(arena, privateName, current, name), location });
        return true;
    }

    template<typename T> bool visit(Seq<T> nodes)
    {
        for (Node* node : nodes)
            TRY(visit(node));
        return true;
    }
    bool visitChildren(Node* node) { return forEachChild(node, [&](Node* child) { return visit(child); }); }

    bool visitKeywords(Seq<Keyword*> keywords)
    {
        for (Keyword* keyword : keywords)
            TRY(checkName(keyword->arg, *keyword, Context::Store));
        return visit(keywords);
    }

    void enterTypeParameters(JSString* name, Seq<TypeParam*> parameters, Stmt* s)
    {
        bool inClass = current->type == Block::Class;
        enter(name, Block::TypeParameters, parameters.data(), *s);
        seeClassScope(inClass);
    }

    bool allowsTopLevelAwait() { return future.flags & PyCF_ALLOW_TOP_LEVEL_AWAIT && current->type == Block::Module; }
    bool isAsyncDef() { return current->type == Block::Function && current->coroutine; }

    bool visitParameters(Arguments* a)
    {
        for (auto parameters : { a->posonlyargs, a->args, a->kwonlyargs }) {
            for (Arg* arg : parameters)
                TRY(define(arg->arg, DefParam, *arg));
        }
        for (Arg* arg : { a->vararg, a->kwarg })
            TRY(!arg || define(arg->arg, DefParam, *arg));
        current->varargs = a->vararg;
        current->varkeywords = a->kwarg;
        return true;
    }

    bool visitFunction(FunctionDef& s)
    {
        Arguments* a = s.args;
        TRY(define(s.name, DefLocal, s) && visit(a->defaults) && visit(a->kw_defaults) && visit(s.decorator_list));
        if (!s.type_params.isEmpty()) {
            enterTypeParameters(s.name, s.type_params, &s);
            define(STR(".defaults"), DefParam, s);
            if (std::ranges::any_of(a->kw_defaults, std::identity()))
                define(STR(".kwdefaults"), DefParam, s);
            TRY(visit(s.type_params));
        }
        Block* block = newBlock(s.name, Block::Function, &s, s);
        block->hasDocstring = docString(s.body);

        bool inClass = current->canSeeClassScope || current->type == Block::Class;
        enter(ID(__annotate__), Block::Annotation, a, s);
        current->functionName = s.name;
        seeClassScope(inClass);
        auto annotation = [&](Expr* e) {
            current->annotationsUsed |= !!e;
            return visit(e);
        };
        auto annotated = [&](Arg* arg) { return !arg || annotation(arg->annotation); };
        TRY(std::ranges::all_of(a->posonlyargs, annotated) && std::ranges::all_of(a->args, annotated) && annotated(a->vararg) && annotated(a->kwarg)
            && std::ranges::all_of(a->kwonlyargs, annotated) && annotation(s.returns));
        exit();

        enter(block);
        block->coroutine = s.is<AsyncFunctionDef>();
        TRY(visitParameters(a) && visit(s.body));
        exit();
        if (!s.type_params.isEmpty())
            exit();
        return true;
    }

    bool visitClass(ClassDef& s)
    {
        TRY(define(s.name, DefLocal, s) && visit(s.decorator_list));
        SetForScope restore(privateName, privateName);
        bool isGeneric = !s.type_params.isEmpty();
        if (isGeneric) {
            enterTypeParameters(s.name, s.type_params, &s);
            define(STR(".type_params"), DefLocal | Use, s);
            define(STR(".generic_base"), DefLocal | Use, s);
            privateName = s.name;
            current->mangledNames = &table.mangledNameSets.alloc();
            TRY(visit(s.type_params));
        }
        TRY(visit(s.bases) && visitKeywords(s.keywords));
        enter(s.name, Block::Class, &s, s);
        privateName = s.name;
        if (isGeneric) {
            define(ID(__type_params__), DefLocal, s);
            define(STR(".type_params"), Use, s);
        }
        current->hasDocstring = docString(s.body);
        TRY(visit(s.body));
        exit();
        if (isGeneric)
            exit();
        return true;
    }

    bool visitTypeAlias(TypeAlias& s)
    {
        TRY(visit(s.name));
        JSString* name = s.name->as<Name>().id;
        bool inClass = current->type == Block::Class;
        if (!s.type_params.isEmpty()) {
            enterTypeParameters(name, s.type_params, &s);
            TRY(visit(s.type_params));
        }
        enter(name, Block::TypeAlias, &s, s);
        seeClassScope(inClass);
        TRY(visit(s.value));
        exit();
        if (!s.type_params.isEmpty())
            exit();
        return true;
    }

    bool visitAnnotatedAssignment(AnnAssign& s)
    {
        current->annotationsUsed = true;
        if (auto* target = s.target->tryAs<Name>()) {
            int flags = lookup(current, target->id);
            if (flags & (DefGlobal | DefNonlocal) && current != table.top && s.simple)
                return error(s, flags & DefGlobal ? "annotated name '%U' can't be global" : "annotated name '%U' can't be nonlocal", target->id);
            if (s.simple || s.value)
                TRY(define(target->id, s.simple ? DefAnnotated | DefLocal : DefLocal, *target));
        } else
            TRY(visit(s.target));

        Block* parent = current;
        if (((parent->type == Block::Class && parent->inConditionalBlock) || parent->type == Block::Module) && !parent->hasConditionalAnnotations) {
            parent->hasConditionalAnnotations = true;
            define(ID(__conditional_annotations__), Use, s);
        }
        if (parent->annotationBlock)
            enter(parent->annotationBlock, false);
        else {
            enter(ID(__annotate__), Block::Annotation, secondKey(parent), *s.annotation);
            parent->annotationBlock = current;
            if (parent->type == Block::Class && !(future.flags & CO_FUTURE_ANNOTATIONS)) {
                parent->needsClassDict = true;
                seeClassScope(true);
            }
        }
        current->inUnevaluatedAnnotation = parent->type == Block::Function;
        TRY(visit(s.annotation));
        current->inUnevaluatedAnnotation = false;
        exit();
        return visit(s.value);
    }

    bool checkLazyImport(Stmt& s, const char* kind)
    {
        const char* where = current->inTryBlock ? "try/except blocks" : current->type == Block::Function ? "functions" : current->type == Block::Class ? "classes" : nullptr;
        return where ? error(s, "lazy %s not allowed inside %s", kind, where) : true;
    }

    bool visitImportFrom(ImportFrom& s)
    {
        if (s.is_lazy) {
            TRY(checkLazyImport(s, "from ... import"));
            if (std::ranges::any_of(s.names, [](Alias* alias) { return alias->name == STR("*"); }))
                return error(s, "lazy from ... import * is not allowed");
        }
        TRY(visit(s.names));
        auto& last = future.location;
        if (!s.level && s.module == ID(__future__) && (s.lineno > last.lineno || (s.lineno == last.end_lineno && s.col_offset > last.end_col_offset)))
            return error(s, "from __future__ imports must occur at the beginning of the file");
        return true;
    }

    bool visitAlias(Alias& alias)
    {
        JSString* name = alias.asname ? alias.asname : alias.name;
        if (name == STR("*"))
            return current->type == Block::Module ? true : error(alias, "import * only allowed at module level");
        if (size_t dot = view(name).find('.'); dot != notFound)
            name = arena.keep(intern(view(name).left(dot)));
        return define(name, DefImport, alias);
    }

    bool visitDeclaration(Global& s, int flag, const char* kind)
    {
        for (JSString* name : s.names) {
            int flags = lookup(current, name);
            if (flags & (DefParam | DefLocal | Use | DefAnnotated)) {
                return error(s, flags & DefParam ? "name '%U' is parameter and %s" : flags & Use ? "name '%U' is used prior to %s declaration"
                    : flags & DefAnnotated ? "annotated name '%U' can't be %s" : "name '%U' is assigned to before %s declaration", name, kind);
            }
            TRY(declare(name, flag, s));
        }
        return true;
    }

    bool rejectInAnnotation(const char* what, Node* e)
    {
        const char* where = current->type == Block::Annotation ? "an annotation" : current->type == Block::TypeVariable ? current->scopeInfo
            : current->type == Block::TypeAlias ? "a type alias" : current->type == Block::TypeParameters ? "the definition of a generic" : nullptr;
        return where ? error(*e, "%s cannot be used within %s", what, where) : true;
    }

    bool extendNamedExpressionScope(Name& target)
    {
        for (Block* block : stack | std::views::reverse) {
            if (block->comprehension) {
                int flags = lookup(block, target.id);
                if (flags & DefComprehensionIterator && flags & DefLocal)
                    return error(target, "assignment expression cannot rebind comprehension iteration variable '%U'", target.id);
                continue;
            }
            switch (block->type) {
            case Block::Function:
                return declare(target.id, lookup(block, target.id) & DefGlobal ? DefGlobal : DefNonlocal, target) && defineIn(block, target.id, DefLocal, target);
            case Block::Module:
                return declare(target.id, DefGlobal, target) && defineIn(block, target.id, DefGlobal, target);
            case Block::Annotation:
                continue;
            default:
                return error(target, "assignment expression within a comprehension cannot be used %s", block->type == Block::Class ? "in a class body"
                    : block->type == Block::TypeParameters ? "within the definition of a generic" : block->type == Block::TypeAlias ? "in a type alias" : "in a TypeVar bound");
            }
        }
        RELEASE_ASSERT_NOT_REACHED();
    }

    bool visitIterable(Expr* e)
    {
        SetForScope depth(current->comprehensionIterableDepth, current->comprehensionIterableDepth + 1);
        return visit(e);
    }

    bool visitComprehension(Node* e, JSString* name, const char* kind, Seq<Comprehension*> generators, Expr* element, Expr* value = nullptr)
    {
        TRY(visitIterable(generators[0]->iter));
        enter(name, Block::Function, e, *e);
        current->comprehension = kind;
        current->coroutine = generators[0]->is_async;
        define(STR(".0"), DefParam, *e);
        for (auto& generator : generators) {
            current->inComprehensionTarget = true;
            TRY(visit(generator->target));
            current->inComprehensionTarget = false;
            TRY((&generator == generators.begin() || visitIterable(generator->iter)) && visit(generator->ifs));
            current->coroutine |= !!generator->is_async;
        }
        TRY(visit(value) && visit(element));
        current->generator = e->is<GeneratorExp>();
        bool isAsync = current->coroutine && !current->generator;
        exit();
        if (isAsync && !isAsyncDef() && !current->comprehension && !allowsTopLevelAwait())
            return error(*e, "asynchronous comprehension outside of an asynchronous function");
        current->coroutine |= isAsync;
        return true;
    }

    bool visitBoundOrDefault(Expr* e, JSString* name, const void* key, const char* scopeInfo)
    {
        if (!e)
            return true;
        bool inClass = current->canSeeClassScope;
        enter(name, Block::TypeVariable, key, *e);
        seeClassScope(inClass);
        current->scopeInfo = scopeInfo;
        TRY(visit(e));
        exit();
        return true;
    }

    bool visitTypeParameter(Node* node)
    {
        JSString* name = viewAs<ParamSpec>(node).name;
        TRY(define(name, DefTypeParam | DefLocal, *node));
        if (name == ID(__classdict__))
            return error(*node, "reserved name '%U' cannot be used for type parameter", name);
        if (auto* variable = node->tryAs<TypeVar>()) {
            return visitBoundOrDefault(variable->bound, name, node, variable->bound && variable->bound->is<Tuple>() ? "a TypeVar constraint" : "a TypeVar bound")
                && visitBoundOrDefault(variable->default_value, name, secondKey(node), "a TypeVar default");
        }
        return visitBoundOrDefault(viewAs<ParamSpec>(node).default_value, name, node, node->is<ParamSpec>() ? "a ParamSpec default" : "a TypeVarTuple default");
    }

    bool visit(Node* node)
    {
        if (!node)
            return true;
        ENTER_RECURSIVE();
        auto bind = [&](JSString* name) { return !name || define(name, DefLocal, *node); };
        switch (node->kind) {
        case Kind::Constant:
            return true;
        case Kind::Name: {
            auto& e = node->as<Name>();
            if (current->inUnevaluatedAnnotation)
                return true;
            TRY(define(e.id, e.ctx == Context::Load ? Use : DefLocal, e, e.ctx));
            if (e.ctx == Context::Load && e.id == ID(super) && current->isFunctionLike())
                return define(ID(__class__), Use, e);
            return true;
        }
        case Kind::Attribute:
            return checkName(node->as<Attribute>().attr, *node, node->as<Attribute>().ctx) && visit(node->as<Attribute>().value);
        case Kind::Call:
            return visit(node->as<Call>().func) && visit(node->as<Call>().args) && visitKeywords(node->as<Call>().keywords);
        case Kind::FunctionDef:
        case Kind::AsyncFunctionDef:
            return visitFunction(viewAs<FunctionDef>(node));
        case Kind::ClassDef:
            return visitClass(node->as<ClassDef>());
        case Kind::TypeAlias:
            return visitTypeAlias(node->as<TypeAlias>());
        case Kind::AnnAssign:
            return visitAnnotatedAssignment(node->as<AnnAssign>());
        case Kind::AsyncFor:
        case Kind::AsyncWith:
            current->coroutine |= allowsTopLevelAwait();
            if (!current->coroutine)
                return error(*node, node->is<AsyncFor>() ? "'async for' outside async function" : "'async with' outside async function");
            [[fallthrough]];
        case Kind::For:
        case Kind::While:
        case Kind::If:
        case Kind::Match:
        case Kind::With: {
            SetForScope conditional(current->inConditionalBlock, true);
            return visitChildren(node);
        }
        case Kind::Try:
        case Kind::TryStar: {
            SetForScope conditional(current->inConditionalBlock, true);
            SetForScope inTry(current->inTryBlock, true);
            return visitChildren(node);
        }
        case Kind::Import:
            return (!node->as<Import>().is_lazy || checkLazyImport(node->as<Import>(), "import")) && visitChildren(node);
        case Kind::ImportFrom:
            return visitImportFrom(node->as<ImportFrom>());
        case Kind::Alias:
            return visitAlias(node->as<Alias>());
        case Kind::Global:
            return visitDeclaration(viewAs<Global>(node), DefGlobal, "global");
        case Kind::Nonlocal:
            return visitDeclaration(viewAs<Global>(node), DefNonlocal, "nonlocal");
        case Kind::ExceptHandler:
            return visit(node->as<ExceptHandler>().type) && bind(node->as<ExceptHandler>().name) && visit(node->as<ExceptHandler>().body);
        case Kind::NamedExpr: {
            auto& e = node->as<NamedExpr>();
            TRY(rejectInAnnotation("named expression", node));
            if (current->comprehensionIterableDepth > 0)
                return error(e, "assignment expression cannot be used in a comprehension iterable expression");
            return (!current->comprehension || extendNamedExpressionScope(e.target->as<Name>())) && visit(e.value) && visit(e.target);
        }
        case Kind::Lambda: {
            auto& e = node->as<Lambda>();
            TRY(visit(e.args->defaults) && visit(e.args->kw_defaults));
            enter(STR("<lambda>"), Block::Function, node, e);
            TRY(visitParameters(e.args) && visit(e.body));
            exit();
            return true;
        }
        case Kind::GeneratorExp:
            return visitComprehension(node, STR("<genexpr>"), "generator expression", viewAs<ListComp>(node).generators, viewAs<ListComp>(node).elt);
        case Kind::ListComp:
            return visitComprehension(node, STR("<listcomp>"), "list comprehension", viewAs<ListComp>(node).generators, viewAs<ListComp>(node).elt);
        case Kind::SetComp:
            return visitComprehension(node, STR("<setcomp>"), "set comprehension", viewAs<ListComp>(node).generators, viewAs<ListComp>(node).elt);
        case Kind::DictComp:
            return visitComprehension(node, STR("<dictcomp>"), "dict comprehension", node->as<DictComp>().generators, node->as<DictComp>().key, node->as<DictComp>().value);
        case Kind::Yield:
        case Kind::YieldFrom:
            TRY(rejectInAnnotation("yield expression", node) && visitChildren(node));
            current->generator = true;
            return current->comprehension ? error(*node, "'yield' inside %s", current->comprehension) : true;
        case Kind::Await:
            TRY(rejectInAnnotation("await expression", node));
            if (!allowsTopLevelAwait()) {
                if (!current->isFunctionLike())
                    return error(*node, "'await' outside function");
                if (!isAsyncDef() && !current->comprehension)
                    return error(*node, "'await' outside async function");
            }
            TRY(visitChildren(node));
            current->coroutine = true;
            return true;
        case Kind::TypeVar:
        case Kind::TypeVarTuple:
        case Kind::ParamSpec:
            return visitTypeParameter(node);
        case Kind::MatchStar:
            return bind(node->as<MatchStar>().name);
        case Kind::MatchMapping:
            return visitChildren(node) && bind(node->as<MatchMapping>().rest);
        case Kind::MatchAs:
            return visitChildren(node) && bind(node->as<MatchAs>().name);
        case Kind::MatchClass: {
            auto& p = node->as<MatchClass>();
            TRY(visit(p.cls) && visit(p.patterns));
            for (ssize i = 0; i < p.kwd_attrs.size(); ++i)
                TRY(checkName(p.kwd_attrs[i], *p.kwd_patterns[i], Context::Store));
            return visit(p.kwd_patterns);
        }
        default:
            return visitChildren(node);
        }
    }

    // Second pass: resolve each name to a scope.

    Failure errorAtDirective(Block* block, JSString* name, const char* text)
    {
        for (auto& [directive, location] : block->directives) {
            if (directive == name)
                return error(location, text, name);
        }
        return runtimeError("BUG: internal directive bookkeeping broken");
    }

    std::optional<Scope> analyzeName(Block* block, JSString* name, int flags, NameMap& bound, NameMap& free, NameMap& typeParameters, Block* classBlock)
    {
        if (flags & DefGlobal) {
            if (flags & DefNonlocal)
                return errorAtDirective(block, name, "name '%U' is nonlocal and global");
            bound.remove(name);
            return GlobalExplicit;
        }
        if (flags & DefNonlocal) {
            if (block == table.top)
                return errorAtDirective(block, name, "nonlocal declaration not allowed at module level");
            if (!bound.contains(name))
                return errorAtDirective(block, name, "no binding for nonlocal '%U' found");
            if (typeParameters.contains(name))
                return errorAtDirective(block, name, "nonlocal binding not allowed for type parameter '%U'");
        } else if (flags & DefBound) {
            if (flags & DefTypeParam)
                typeParameters.add(name);
            else
                typeParameters.remove(name);
            return Local;
        } else {
            int classFlags = classBlock ? classBlock->symbols.get(name) : 0;
            if (classFlags & DefGlobal)
                return GlobalExplicit;
            if ((classFlags & DefBound && !(classFlags & DefNonlocal)) || !bound.contains(name))
                return GlobalImplicit;
        }
        free.add(name);
        return Free;
    }

    void inlineComprehension(Block* block, Block* comprehension, NameMap& free, NameMap& inlinedCells)
    {
        Vector<JSString*, 3> removed;
        auto dropUnlessChildNeeds = [&](JSString* name) {
            if (std::ranges::none_of(comprehension->children, [&](Block* child) { return child->scope(name) == Free; }))
                free.remove(name);
        };
        for (auto [name, flags] : comprehension->symbols) {
            if (flags & DefParam)
                continue;
            Scope scope = scopeOf(flags);
            if (scope == Cell || flags & DefComprehensionCell)
                inlinedCells.add(name);
            if (scope == Free && block->type == Block::Class && (name == ID(__class__) || name == ID(__classdict__) || name == ID(__conditional_annotations__))) {
                scope = GlobalImplicit;
                dropUnlessChildNeeds(name);
                removed.append(name);
            }
            int* existing = block->symbols.find(name);
            if (!existing)
                block->symbols.add(name, (flags & ((1 << scopeOffset) - 1)) | scope << scopeOffset);
            else if (block->type != Block::Class) {
                if (scope == Free)
                    *existing |= flags & Use;
                if (*existing & DefBound)
                    dropUnlessChildNeeds(name);
            }
        }
        for (JSString* name : removed)
            comprehension->symbols.remove(name);
    }

    bool analyze(Block* block, NameMap bound, NameMap& free, NameMap typeParameters, Block* classBlock)
    {
        ENTER_RECURSIVE();
        bool isClass = block->type == Block::Class;
        NameMap newBound;
        NameMap newFree;
        NameMap inlinedCells;
        if (isClass)
            newBound = bound;
        for (auto& [name, flags] : block->symbols)
            flags |= TRY(analyzeName(block, name, flags, bound, free, typeParameters, classBlock)) << scopeOffset;
        if (block->children.isEmpty())
            return true;
        if (isClass) {
            for (JSString* name : { ID(__class__), ID(__classdict__), ID(__conditional_annotations__) })
                newBound.add(name);
        } else {
            newBound = bound;
            for (auto [name, flags] : block->symbols) {
                if (scopeOf(flags) == Local && block->isFunctionLike())
                    newBound.add(name);
            }
        }

        Vector<Block*> children;
        for (Block* child : block->children) {
            NameMap childFree;
            TRY(analyze(child, newBound, childFree, typeParameters, !child->canSeeClassScope ? nullptr : isClass ? block : classBlock));
            child->inlined = child->comprehension && !child->generator && !block->canSeeClassScope;
            if (child->inlined) {
                inlineComprehension(block, child, childFree, inlinedCells);
                children.appendVector(child->children);
            } else
                children.append(child);
            newFree.addAll(childFree);
        }
        block->children = WTF::move(children);

        if (isClass) {
            block->needsClassClosure |= newFree.remove(ID(__class__));
            block->needsClassDict |= newFree.remove(ID(__classdict__));
            block->hasConditionalAnnotations |= newFree.remove(ID(__conditional_annotations__));
        }
        for (auto& [name, flags] : block->symbols) {
            bool isInlinedCell = inlinedCells.contains(name);
            if (isInlinedCell)
                flags |= DefComprehensionCell;
            if (block->isFunctionLike() && scopeOf(flags) == Local && (newFree.remove(name) || isInlinedCell))
                flags += (Cell - Local) << scopeOffset;
        }
        for (auto [name, unused] : newFree) {
            if (int* flags = block->symbols.find(name)) {
                if (isClass || block->canSeeClassScope)
                    *flags |= DefFreeClass;
            } else if (block == table.top || bound.contains(name))
                block->symbols.add(name, Free << scopeOffset);
        }
        free.addAll(newFree);
        return true;
    }
};

struct Preprocessor {
    Arena& arena;
    JSValue filename;
    JSValue module;
    int optimize;
    bool keepsAnnotationText;
    bool syntaxCheckOnly;
    bool enableWarnings;
    bool inFinally { false };

    bool becomeConstant(Node* node, JSValue value)
    {
        if (!value) {
            TRY(!errorMatches(ty().KeyboardInterrupt));
            clearError();
            return true;
        }
        static_assert(sizeof(Constant) <= sizeof(Name) && sizeof(Constant) <= sizeof(UnaryOp));
        node->kind = Kind::Constant;
        node->as<Constant>().value = arena.keep(value);
        node->as<Constant>().prefix = nullptr;
        return true;
    }

    // '%s' % (a,) -> f'{a!s}'
    bool optimizeFormat(Node* node, Str text, Seq<Expr*> arguments)
    {
        static constexpr Location nowhere { -1, -1, -1, -1 };
        Vector<Expr*, 8> values;
        ssize position = 0;
        ssize used = 0;
        auto next = [&] -> char32_t { return position < text.size() ? text[position++] : 0; };
        while (true) {
            StrBuilder literal;
            for (; position < text.size(); ++position) {
                if (text[position] == '%') {
                    if (position + 1 == text.size() || text[position + 1] != '%')
                        break;
                    ++position;
                }
                literal.append(text[position]);
            }
            if (!literal.isEmpty())
                values.append(makeConstant(arena.keep(TRY(literal.finish())), nullptr, nowhere, arena));
            if (position++ >= text.size())
                break;
            if (used >= arguments.size())
                return true;
            bool leftJustify = false;
            char32_t c = next();
            for (; c == '-' || c == '+' || c == ' ' || c == '#' || c == '0'; c = next())
                leftJustify |= c == '-';
            auto number = [&] {
                int result = 0;
                for (int digits = 0; digits < 2 && isASCIIDigit(c); ++digits, c = next())
                    result = result * 10 + c - '0';
                return result;
            };
            StrBuilder spec;
            if (isASCIIDigit(c))
                spec.appendFormat(leftJustify ? "%d" : ">%d", number());
            if (c == '.') {
                c = next();
                spec.appendFormat(".%d", number());
            }
            if (c != 's' && c != 'r' && c != 'a')
                return true;
            Expr* argument = arguments[used++];
            values.append(makeFormattedValue(argument, c, spec.isEmpty() ? nullptr : makeConstant(arena.keep(TRY(spec.finish())), nullptr, nowhere, arena), *argument, arena));
        }
        if (used == arguments.size()) {
            node->kind = Kind::JoinedStr;
            node->as<JoinedStr>().values = arena.sequence(values.span());
        }
        return true;
    }

    bool foldPatternConstant(Expr* node)
    {
        if (syntaxCheckOnly)
            return true;
        if (auto* unary = node->tryAs<UnaryOp>(); unary && unary->operand->is<Constant>() && (unary->op == UnaryOperator::USub || unary->op == UnaryOperator::UAdd))
            return becomeConstant(node, (unary->op == UnaryOperator::USub ? negative : positive)(unary->operand->as<Constant>().value));
        if (auto* binary = node->tryAs<BinOp>(); binary && binary->right->is<Constant>() && (binary->op == Operator::Add || binary->op == Operator::Sub)) {
            TRY(foldPatternConstant(binary->left));
            if (binary->left->is<Constant>())
                return becomeConstant(node, (binary->op == Operator::Add ? add : subtract)(binary->left->as<Constant>().value, binary->right->as<Constant>().value));
        }
        return true;
    }

    template<typename T> bool visit(Seq<T> nodes) { return std::ranges::all_of(nodes, [&](Node* node) { return visit(node); }); }
    bool visitChildren(Node* node) { return forEachChild(node, [&](Node* child) { return visit(child); }); }
    bool visitAnnotation(Expr* e) { return keepsAnnotationText || visit(e); }
    bool visitBlock(Seq<Stmt*> body, bool isFinally)
    {
        SetForScope scope(inFinally, isFinally);
        return visit(body);
    }

    bool visitBody(Seq<Stmt*> body, bool isFinally)
    {
        bool hasDocstring = docString(body);
        if (hasDocstring && optimize >= 2) {
            if (body.size() == 1)
                body[0] = makePass({ body[0]->lineno, body[0]->col_offset, body[0]->lineno, body[0]->col_offset + 4 }, arena);
            else {
                std::shift_left(body.begin(), body.end(), 1);
                --body.data()->size;
            }
            hasDocstring = false;
        }
        TRY(visitBlock(body, isFinally));
        if (!hasDocstring && docString(body)) {
            auto& first = body[0]->as<ExprStmt>();
            first.value = makeJoinedStr(arena.sequence(std::span { &first.value, 1 }), first, arena);
        }
        return true;
    }

    bool visit(Node* node)
    {
        if (!node)
            return true;
        ENTER_RECURSIVE();
        switch (node->kind) {
        case Kind::Constant:
        case Kind::FunctionType:
            return true;
        case Kind::Name:
            if (!syntaxCheckOnly && node->as<Name>().ctx == Context::Load && node->as<Name>().id == ID(__debug__))
                return becomeConstant(node, jsBoolean(!optimize));
            return true;
        case Kind::BinOp: {
            auto& e = node->as<BinOp>();
            TRY(visitChildren(node));
            if (!syntaxCheckOnly && e.op == Operator::Mod && e.left->is<Constant>() && e.left->as<Constant>().value.isString() && e.right->is<Tuple>()
                && std::ranges::none_of(e.right->as<Tuple>().elts, &Node::is<Starred>))
                return optimizeFormat(node, asString(e.left->as<Constant>().value), e.right->as<Tuple>().elts);
            return true;
        }
        case Kind::Module:
            return visitBody(node->as<Module>().body, false);
        case Kind::FunctionDef:
        case Kind::AsyncFunctionDef: {
            auto& s = viewAs<FunctionDef>(node);
            return visit(s.type_params) && visit(s.args) && visitBody(s.body, false) && visit(s.decorator_list) && visitAnnotation(s.returns);
        }
        case Kind::ClassDef: {
            auto& s = node->as<ClassDef>();
            return visit(s.type_params) && visit(s.bases) && visit(s.keywords) && visitBody(s.body, inFinally) && visit(s.decorator_list);
        }
        case Kind::Arg:
            return visitAnnotation(node->as<Arg>().annotation);
        case Kind::AnnAssign:
            return visit(node->as<AnnAssign>().target) && visitAnnotation(node->as<AnnAssign>().annotation) && visit(node->as<AnnAssign>().value);
        case Kind::For:
        case Kind::AsyncFor: {
            auto& s = viewAs<For>(node);
            return visit(s.target) && visit(s.iter) && visitBlock(s.body, false) && visit(s.orelse);
        }
        case Kind::While:
            return visit(node->as<While>().test) && visitBlock(node->as<While>().body, false) && visit(node->as<While>().orelse);
        case Kind::Try:
        case Kind::TryStar: {
            auto& s = viewAs<Try>(node);
            return visit(s.body) && visit(s.handlers) && visit(s.orelse) && visitBlock(s.finalbody, true);
        }
        case Kind::Return:
        case Kind::Break:
        case Kind::Continue:
            if (enableWarnings && inFinally) {
                JSString* message = TRY(format("'%s' in a 'finally' block", node->is<Return>() ? "return" : node->is<Break>() ? "break" : "continue"));
                TRY(emitSyntaxWarning(message, filename, node->lineno, node->col_offset + 1, node->end_lineno, node->end_col_offset + 1, module));
            }
            return visitChildren(node);
        case Kind::MatchValue:
            return foldPatternConstant(node->as<MatchValue>().value);
        case Kind::MatchMapping:
            for (Expr* key : node->as<MatchMapping>().keys)
                TRY(foldPatternConstant(key));
            return visit(node->as<MatchMapping>().patterns);
        default:
            return visitChildren(node);
        }
    }
};

} // namespace

bool preprocess(Root* root, Arena& arena, JSValue filename, int optimize, int features, bool syntaxCheckOnly, bool enableWarnings, JSValue module)
{
    return Preprocessor { arena, filename, module, optimize, !!(features & CO_FUTURE_ANNOTATIONS), syntaxCheckOnly, enableWarnings }.visit(root);
}

} // namespace AST

bool SymbolTable::build(AST::Root* root, AST::Arena& arena, JSValue filename, const FutureFeatures& future)
{
    if (root->is<AST::FunctionType>())
        return runtimeError("this compiler does not handle FunctionTypes");
    AST::SymbolTableBuilder builder { *this, arena, filename, future };
    builder.enter(ID(top), Block::Module, root, { });
    top = builder.current;
    top->hasDocstring = root->is<AST::Module>() && AST::docString(root->as<AST::Module>().body);
    NameMap free;
    return builder.visitChildren(root) && builder.analyze(top, { }, free, { }, nullptr);
}

std::optional<FutureFeatures> futureFeatures(AST::Root* root, JSValue filename)
{
    FutureFeatures result;
    if (!root->is<AST::Module>() && !root->is<AST::Interactive>())
        return result;
    auto body = AST::viewAs<AST::Interactive>(root).body;
    for (ssize i = !!AST::docString(body); i < body.size(); ++i) {
        auto* s = body[i]->tryAs<AST::ImportFrom>();
        if (!s || s->level || s->module != ID(__future__))
            break;
        for (auto* alias : s->names) {
            JSString* name = alias->name;
            if (name == ID(barry_as_FLUFL))
                result.flags |= CO_FUTURE_BARRY_AS_BDFL;
            else if (name == ID(annotations))
                result.flags |= CO_FUTURE_ANNOTATIONS;
            else if (name == ID(braces))
                return withoutLocationInArgs(raiseSyntaxError(STR("not a chance"), filename, *alias));
            else if (name != ID(nested_scopes) && name != ID(generators) && name != ID(division) && name != ID(absolute_import) && name != ID(with_statement)
                && name != ID(print_function) && name != ID(unicode_literals) && name != ID(generator_stop))
                return withoutLocationInArgs(raiseSyntaxError(format("future feature %.100U is not defined", name), filename, *alias));
        }
        result.location = *s;
    }
    return result;
}

} // namespace JSC::Py
