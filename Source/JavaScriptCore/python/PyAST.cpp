#include "config.h"
#include "PyAST.h"

#include "PyCode.h"
#include "PyLexer.h"
#include "PyParser.h"
#include "PySymbolTable.h"

namespace JSC::Py {

PY_TYPE(AST, "ast.AST", PyInstance, object)

namespace AST {

// Nodes as objects

constexpr FieldInfo attributes[] = { { "lineno", Sort::Int, false, false, false, 0 }, { "col_offset", Sort::Int, false, false, false, 4 }, { "end_lineno", Sort::Int, false, true, false, 8 }, { "end_col_offset", Sort::Int, false, true, false, 12 } };
static const SortInfo& infoOf(Sort sort) { return sortInfos[static_cast<unsigned>(sort)]; }
static std::span<const FieldInfo> attributesOf(Sort sort) { return std::span(attributes).first(infoOf(sort).attributes ? 4 : 0); }
static PyTuple* namesOf(std::span<const FieldInfo> fields)
{
    PyTuple* names = newTuple(fields.size());
    for (size_t i = 0; i < fields.size(); ++i)
        names->set(i, intern(fields[i].name));
    return names;
}

// The types of the sorts, the types of the kinds, the field names of the kinds, the instances of the enumerators and all the types in order.
static PyTuple* createTypes()
{
    PyTuple* sorts = newTuple(numberOfSorts);
    PyTuple* kinds = newTuple(numberOfKinds);
    PyTuple* fieldNames = newTuple(numberOfKinds);
    PyTuple* singletons = newTuple(numberOfSorts);
    PyList* all = newList();
    auto create = [&](const char* name, JSValue base, const char* doc, Sort sort, std::span<const FieldInfo> fields = { }) {
        PyDict* dict = newDict();
        PyTuple* names = namesOf(fields);
        for (auto [key, value] : { std::pair<JSString*, JSValue> { ID(_fields), names }, { ID(__match_args__), names }, { ID(__module__), ID(ast) }, { ID(__doc__), newStr(doc) } })
            dict->set(key, value);
        PyType* type = asType(call(ty().type, intern(name), tupleOf(base), dict));
        if (base == TYPE(AST))
            type->dict()->set(ID(_attributes), namesOf(attributesOf(sort)));
        for (auto group : { fields, base == TYPE(AST) && infoOf(sort).attributes == SortInfo::OptionalEnd ? attributes : std::span<const FieldInfo> { } }) {
            for (auto& field : group | std::views::filter([](auto& field) { return field.isOptional && !field.isSequence; }))
                type->dict()->set(intern(field.name), None);
        }
        all->append(type);
        return type;
    };
    auto annotate = [&](JSValue type, std::span<const FieldInfo> fields) {
        PyDict* annotations = newDict();
        for (auto& field : fields) {
            JSValue fieldType = sorts->at(static_cast<int>(field.sort));
            annotations->set(intern(field.name), field.isSequence ? newGenericAlias(ty().list, fieldType) : field.isOptional ? unionOf(fieldType, None) : fieldType);
        }
        setAttr(type, ID(_field_types), annotations);
        setAttr(type, ID(__annotations__), annotations);
    };
    for (unsigned i = 0, kind = 0; i < numberOfSorts; ++i) {
        auto sort = static_cast<Sort>(i);
        auto& info = sortInfos[i];
        sorts->set(i, info.shape == SortInfo::Builtin ? std::array { ty().str, ty().str, ty().object, ty().int_ }[i] : info.shape == SortInfo::Product ? TYPE(AST) : create(info.name, TYPE(AST), info.doc, sort));
        for (; kind < numberOfKinds && nodeInfos[kind].sort == sort; ++kind) {
            kinds->set(kind, create(nodeInfos[kind].name, sorts->at(i), nodeInfos[kind].doc, sort, nodeInfos[kind].fields));
            fieldNames->set(kind, add(namesOf(nodeInfos[kind].fields), namesOf(attributesOf(sort))));
        }
        if (info.shape == SortInfo::Product)
            sorts->set(i, kinds->at(kind - 1));
        singletons->set(i, newList());
        for (const char* name : info.enumerators) {
            asList(singletons->at(i))->append(create(name, sorts->at(i), name, sort)->allocate());
            annotate(all->span().back(), { });
        }
    }
    for (unsigned kind = 0; kind < numberOfKinds; ++kind)
        annotate(kinds->at(kind), nodeInfos[kind].fields);
    return tupleOf(sorts, kinds, fieldNames, singletons, all->toTuple());
}
enum Table { Sorts, Kinds, FieldNames, Singletons, AllTypes };
static PyTuple* table(Table index) { return asTuple(asTuple(UNTIL(EndOfSyntaxTrees, createTypes()))->at(index)); }
static JSValue entry(Table index, auto key) { return table(index)->at(static_cast<int>(key)); }
static bool isAbstractType(JSValue type)
{
    ssize i = std::ranges::find(*table(Sorts), type) - table(Sorts)->begin();
    return type == TYPE(AST) || (i < numberOfSorts && (sortInfos[i].shape == SortInfo::Sum || sortInfos[i].shape == SortInfo::Enum));
}
Truth isNode(JSValue value) { return isInstance(value, TYPE(AST)); }

static JSValue toObject(Sort sort, void* const& value)
{
    if (auto shape = infoOf(sort).shape; shape == SortInfo::Builtin || shape == SortInfo::Enum || !value)
        return sort == Sort::Int ? pyInt(reinterpret_cast<const int&>(value)) : shape == SortInfo::Enum ? asList(entry(Singletons, sort))->at(std::bit_cast<ssize>(value) - 1) : orNone(std::bit_cast<JSValue>(value));
    TRY(checkStack(" during ast construction"));
    auto* node = static_cast<Node*>(value);
    JSObject* result = asType(entry(Kinds, node->kind))->allocate();
    const JSValue* name = asTuple(entry(FieldNames, node->kind))->begin();
    for (auto group : { infoOf(node).fields, attributesOf(sort) }) {
        for (auto& field : tidily(group)) {
            JSValue item = field.isSequence ? newList() : TRY(toObject(field.sort, fieldOf<void*>(node, field)));
            for (void* child : tidily(field.isSequence ? fieldOf<Seq<void*>>(node, field) : nullptr))
                asList(item)->append(TRY(toObject(field.sort, child)));
            TRY(setAttr(result, *name++, item));
        }
    }
    return result;
}
JSValue toObject(Root* root) { return toObject(Sort::Root, root); }

static bool fromObject(JSValue, Sort, Arena&, void*& result);
static bool readFields(JSValue object, Node* node, std::span<const FieldInfo> fields, const char* owner, Arena& arena, bool areAllRequired = false)
{
    for (auto& field : fields) {
        JSValue value = TRY(getOptionalAttr(object, intern(field.name)));
        if (field.isSequence ? !value : field.isOptional && !areAllRequired && !unlessNone(value)) {
            if (field.offset < sizeof(Location))
                fieldOf<int>(node, field) = fieldOf<int>(node, (&field)[-2]);
            continue;
        }
        if (!value || (field.isSequence && !givesList(value)))
            return value ? typeError("%s field \"%s\" must be a list, not a %.200s", owner, field.name, typeOf(value)->shortName()) : typeError("required field \"%s\" missing from %s", field.name, owner);
        TRY(vm().isSafeToRecurseSoft() || stackOverflow((" while traversing '" + std::string(owner) + "' node").c_str()));
        TRY_KEEPING(field.isSequence || fromObject(value, field.sort, arena, fieldOf<void*>(node, field)));
        Seq<void*> items = field.isSequence ? fieldOf<SeqData*>(node, field) = arena.sequence(asList(value)->size()) : nullptr;
        for (ssize i = 0; i < items.size(); ++i) {
            TRY_KEEPING(fromObject(asList(value)->at(i), field.sort, arena, items[i]));
            TRY(items.size() == asList(value)->size() || runtimeError("%s field \"%s\" changed size during iteration", owner, field.name));
        }
    }
    for (auto& field : fields)
        TRY(field.isSequence || field.isOptional || field.sort == Sort::Int || fieldOf<void*>(node, field) || valueError("field '%s' is required for %s", field.name, owner));
    return true;
}

static bool fromObject(JSValue object, Sort sort, Arena& arena, void*& result)
{
    auto& info = infoOf(sort);
    if (sort == Sort::Int) {
        reinterpret_cast<int&>(result) = TRY(isInt(object) ? toCInt(object) : valueError("invalid integer value: %R", object));
        return true;
    }
    if (info.shape == SortInfo::Builtin || (info.shape == SortInfo::Sum && isNone(object))) {
        if (!isExactStr(object) && (sort == Sort::Identifier ? !isNone(object) : sort == Sort::String && !isExactBytes(object)))
            return typeError("AST %s must be of type str", info.name);
        result = std::bit_cast<void*>(arena.keep(sort == Sort::Constant ? canonical(object) : sort == Sort::Identifier && !isNone(object) ? intern(asStr(object)) : unlessNone(object)));
        return true;
    }
    for (size_t i = 0; i < info.enumerators.size(); ++i) {
        if (TRY(isInstance(object, typeOf(asList(entry(Singletons, sort))->at(i)))))
            return result = std::bit_cast<void*>(i + 1);
    }
    Node location { };
    bool isProduct = info.shape == SortInfo::Product;
    TRY_KEEPING(isProduct || readFields(object, &location, attributesOf(sort), info.name, arena, info.attributes == SortInfo::RequiredEnd));
    for (unsigned kind = 0; kind < numberOfKinds; ++kind) {
        if (nodeInfos[kind].sort != sort || !(isProduct || TRY(isInstance(object, entry(Kinds, kind)))))
            continue;
        auto* node = static_cast<Node*>(result = memset(arena.allocateBytes(nodeInfos[kind].size), 0, nodeInfos[kind].size));
        *node = { location, static_cast<Kind>(kind) };
        return readFields(object, node, nodeInfos[kind].fields, nodeInfos[kind].name, arena) && (!isProduct || readFields(object, node, attributesOf(sort), info.name, arena));
    }
    return typeError("expected some sort of %s, but got %R", info.name, object);
}

Root* fromObject(JSValue object, Arena& arena, char mode)
{
    TRY(AUDIT("compile", object, None));
    JSValue required = entry(Kinds, mode == 'x' ? Kind::Module : mode == 'v' ? Kind::Expression : mode == 'i' ? Kind::Interactive : Kind::FunctionType);
    if (!TRY(isInstance(object, required)))
        return typeError("expected %s node, got %.400s", asType(required), typeOf(object)->shortName());
    void* result;
    return fromObject(object, Sort::Root, arena, result) ? static_cast<Root*>(result) : nullptr;
}

// Validation

static bool validateName(JSString* name) { return !name || (name != STR("None") && name != STR("True") && name != STR("False")) || valueError("identifier field can't represent '%U' constant", name); }
static bool validateCapture(JSString* name) { return name == ID(_) ? valueError("can't capture name '_' in patterns") : validateName(name); }
static bool isReal(JSValue value) { return isExactInt(value) || isExactFloat(value); }
static bool isImaginary(JSValue value) { return isExactly(value, ty().complex); }
static bool isLiteral(JSValue value) { return isReal(value) || isImaginary(value) || isExactStr(value) || isExactBytes(value); }
static bool validateConstant(JSValue value)
{
    if (!isExactTuple(value) && !isExactFrozenSet(value))
        return !value.isCell() || value == ellipsis() || isLiteral(value) || typeError("got an invalid type in Constant: %s", typeOf(value)->shortName());
    TRY(checkStack(" during compilation"));
    FOR_EACH(item, value)
        TRY(validateConstant(item));
    return true;
}

static bool validate(Node*, Context = Context::Load, bool allowsStar = false);
static bool validateMatchValue(Expr* value)
{
    auto constant = [](Expr* e) { return e->is<Constant>() ? e->as<Constant>().value : None; };
    auto withoutSign = [&](Expr* e) { return constant(e->is<UnaryOp>() && e->as<UnaryOp>().op >= UnaryOperator::UAdd ? e->as<UnaryOp>().operand : e); };
    TRY(validate(value));
    if (value->is<Constant>())
        return isLiteral(constant(value)) || valueError("unexpected constant inside of a literal pattern");
    auto* sum = value->tryAs<BinOp>();
    return value->is<Attribute>() || value->is<JoinedStr>() || value->is<TemplateStr>() || isReal(withoutSign(value)) || isImaginary(withoutSign(value))
        || (sum && sum->op <= Operator::Sub && isReal(withoutSign(sum->left)) && isImaginary(constant(sum->right))) || valueError("patterns may only match literals and attribute lookups");
}

static bool validateShape(Node* node, bool allowsStar)
{
#define CHECK(Class, ...) case Kind::Class: { [[maybe_unused]] auto& n = viewAs<Class>(node); return __VA_ARGS__; }
    switch (node->kind) {

    CHECK(BoolOp, n.values.size() >= 2 || valueError("BoolOp with less than 2 values"))
    CHECK(Dict, n.keys.size() == n.values.size() || valueError("Dict doesn't have the same number of keys as values"))
    case Kind::SetComp: case Kind::GeneratorExp:
    CHECK(ListComp, n.generators.size() || valueError("comprehension with no generators"))
    CHECK(DictComp, n.generators.size() || valueError("comprehension with no generators"))
    CHECK(Compare, n.comparators.isEmpty() ? valueError("Compare with no comparators") : n.comparators.size() == n.ops.size() || valueError("Compare has a different number of comparators and operands"))
    CHECK(Constant, validateConstant(n.value))
    CHECK(NamedExpr, n.target->is<Name>() || typeError("NamedExpr target must be a Name"))
    CHECK(MatchValue, validateMatchValue(n.value))
    CHECK(MatchSingleton, isNone(n.value) || n.value.isBoolean() || valueError("MatchSingleton can only contain True, False and None"))
    CHECK(MatchMapping, n.keys.size() != n.patterns.size() ? valueError("MatchMapping doesn't have the same number of keys as patterns") : validateCapture(n.rest)
        && std::ranges::all_of(n.keys, [](Expr* key) { return !key || (key->is<Constant>() && (isNone(key->as<Constant>().value) || key->as<Constant>().value.isBoolean())) || validateMatchValue(key); }))
    CHECK(MatchClass, n.kwd_attrs.size() != n.kwd_patterns.size() ? valueError("MatchClass doesn't have the same number of keyword attributes as patterns") : validate(n.cls)
        && [](this auto isDotted, Expr* e) -> bool { return e->is<Attribute>() ? isDotted(e->as<Attribute>().value) : e->is<Name>() || valueError("MatchClass cls field can only contain Name or Attribute nodes."); }(n.cls)
        && std::ranges::all_of(n.kwd_attrs, validateName))
    CHECK(MatchStar, allowsStar ? validateCapture(n.name) : valueError("can't use MatchStar here"))
    CHECK(MatchAs, validateCapture(n.name) && (!n.pattern || n.name || valueError("MatchAs must specify a target name if a pattern is given")))
    CHECK(MatchOr, n.patterns.size() >= 2 || valueError("MatchOr requires at least 2 patterns"))
    CHECK(AnnAssign, n.target->is<Name>() || !n.simple || typeError("AnnAssign with simple non-Name target"))
    CHECK(TypeAlias, n.name->is<Name>() || typeError("TypeAlias with non-Name name"))
    CHECK(Raise, n.exc || !n.cause || valueError("Raise with cause but no exception"))
    CHECK(ImportFrom, n.level >= 0 || valueError("Negative ImportFrom level"))
    default:
        return true;
    }
#undef CHECK
}

static bool validate(Node* node, Context context, bool allowsStar)
{
    auto& info = infoOf(node);
    if (info.sort != Sort::Keyword && info.sort != Sort::Alias) {
        auto [line, column, endLine, endColumn] = static_cast<Location&>(*node);
        if (line > endLine)
            return valueError("AST node line range (%d, %d) is not valid", line, endLine);
        if ((line < 0 && endLine != line) || (column < 0 && column != endColumn))
            return valueError("AST node column range (%d, %d) for line range (%d, %d) is not valid", column, endColumn, line, endLine);
        if (line == endLine && column > endColumn)
            return valueError("line %d, column %d-%d is not a valid range", line, column, endColumn);
    }
    TRY(checkStack(" during compilation") && (!node->is<Name>() || validateName(node->as<Name>().id)));
    auto nameOf = [](Context context) { return infoOf(Sort::Context).enumerators[static_cast<int>(context) - 1]; };
    bool hasContext = !info.fields.empty() && info.fields.back().sort == Sort::Context;
    if (Context actual = hasContext ? fieldOf<Context>(node, info.fields.back()) : Context::Load; actual != context)
        return valueError(hasContext ? "expression must have %s context but has %s instead" : "expression which can't be assigned to in %s context", nameOf(context), nameOf(actual));
    TRY(validateShape(node, allowsStar));
    Vector<FieldInfo, 8> fields(info.fields);
    std::ranges::stable_sort(fields, { }, [&](auto& field) {
        std::string_view name = field.name;
        if (node->is<FunctionDef>() || node->is<AsyncFunctionDef>() || node->is<ClassDef>())
            return name == "body" ? -3 : name == "name" ? -2 : -(name == "type_params");
        return name == "generators" || name == "comparators" || name == "slice" ? -1 : name == "kw_defaults" || name == "annotation" || name == "orelse";
    });
    for (auto& field : fields) {
        std::string_view name = field.name;
        if (auto& n = viewAs<Arguments>(node); name == "defaults")
            TRY(n.defaults.size() > n.posonlyargs.size() + n.args.size() ? valueError("more positional defaults than args on arguments") : n.kw_defaults.size() == n.kwonlyargs.size() || valueError("length of kwonlyargs is not the same as kw_defaults on arguments"));
        Seq<Node*> items = field.isSequence ? fieldOf<Seq<Node*>>(node, field) : nullptr;
        if (field.isSequence && items.isEmpty() && info.sort != Sort::Root && (name == "body" || name == "targets" || name == "items" || name == "cases" || name == "names"))
            return valueError("empty %s on %s", name, info.name);
        if (auto& n = viewAs<Try>(node); name == "handlers" && items.isEmpty() && (n.finalbody.isEmpty() || n.orelse.size()))
            return valueError(n.finalbody.isEmpty() ? "%s has neither except handlers nor finalbody" : "%s has orelse but no except handlers", info.name);
        TRY(field.isNode || (name != "name" && name != "asname") || validateName(fieldOf<JSString*>(node, field)));
        if (!field.isNode || field.sort == Sort::TypeIgnoreBase || (node->is<NamedExpr>() && name == "target"))
            continue;
        Context inner = node->is<Starred>() || node->is<List>() || node->is<Tuple>() ? context : node->is<Delete>() ? Context::Del : name.starts_with("target") || name == "optional_vars" || name == "name" ? Context::Store : Context::Load;
        for (Node* child : field.isSequence ? std::span(items.begin(), items.end()) : std::span(&fieldOf<Node*>(node, field), 1))
            TRY(child ? validate(child, inner, node->is<MatchSequence>()) : field.isOptional || valueError("None disallowed in %s list", field.sort == Sort::Stmt ? "statement" : "expression"));
    }
    return true;
}
bool validate(Root* root) { return validate(static_cast<Node*>(root)); }

// Annotations as strings

enum Precedence { PR_TUPLE, PR_TEST, PR_OR, PR_AND, PR_NOT, PR_CMP, PR_EXPR, PR_BXOR, PR_BAND, PR_SHIFT, PR_ARITH, PR_TERM, PR_FACTOR, PR_POWER, PR_AWAIT, PR_ATOM };
struct Unparser : StrBuilder {
    struct At {
        Expr* expression;
        int level;
    };
    bool put(const char* text) { return append(text), true; }
    bool put(JSString* text) { return !text || (append(text), true); }
    bool put(Expr* e) { return put(At { e, PR_TEST }); }
    bool put(Arg* arg) { return !arg || put(arg->arg, arg->annotation ? ": " : "", arg->annotation); }
    bool put(Keyword* keyword) { return put(keyword->arg, keyword->arg ? "=" : "**", keyword->value); }
    bool put(Seq<Comprehension*> generators)
    {
        for (auto* g : generators)
            TRY(put(g->is_async ? " async for " : " for ", At { g->target, PR_TUPLE }, " in ", At { g->iter, PR_OR }) && std::ranges::all_of(g->ifs, [&](Expr* test) { return put(" if ", At { test, PR_OR }); }));
        return true;
    }
    template<typename T> bool put(Seq<T> items) { return each(items.size(), ", ", [&](ssize i) { return put(items[i]); }); }
    bool put(auto first, auto second, auto... rest) { return put(first) && put(second) && (put(rest) && ...); }
    bool each(ssize count, const char* separator, const auto& function)
    {
        for (ssize i = 0; i < count; ++i)
            TRY(put(i ? separator : "") && function(i));
        return true;
    }
    bool put(Arguments* a)
    {
        ssize first = a->posonlyargs.size(), count = first + a->args.size(), required = count - a->defaults.size();
        bool hasStar = a->vararg || a->kwonlyargs.size();
        return each(count, ", ", [&](ssize i) { return put(i < first ? a->posonlyargs[i] : a->args[i - first]) && (i < required || put("=", a->defaults[i - required])) && put(i + 1 == first ? ", /" : ""); })
            && (!hasStar || put(count ? ", *" : "*", a->vararg)) && each(a->kwonlyargs.size(), "", [&](ssize i) { return put(", ", a->kwonlyargs[i], a->kw_defaults[i] ? "=" : "", a->kw_defaults[i]); })
            && (!a->kwarg || put(count || hasStar ? ", **" : "**", a->kwarg));
    }
    bool constant(JSValue value)
    {
        if (isExactTuple(value))
            return put("(") && each(asTuple(value)->size(), ", ", [&](ssize i) { return constant(asTuple(value)->at(i)); }) && put(asTuple(value)->size() == 1 ? ",)" : ")");
        return put(isExactFloat(value) || isImaginary(value) ? replace(TRY(repr(value)), ID(inf), STR("1e309")) : TRY(repr(value)));
    }
    bool stringPart(Expr* e, bool isFormatSpec)
    {
        if (e->is<Constant>())
            return put(replace(replace(TRY(str(e->as<Constant>().value)), STR("{"), STR("{{")), STR("}"), STR("}}")));
        if (!e->is<JoinedStr>() && !e->is<TemplateStr>())
            return e->is<FormattedValue>() || e->is<Interpolation>() ? put(e) : systemError("unknown expression kind inside f-string or t-string");
        Unparser body;
        isFormatSpec &= e->is<JoinedStr>();
        TRY(std::ranges::all_of(viewAs<JoinedStr>(e).values, [&](Expr* part) { return body.stringPart(part, isFormatSpec); }));
        return isFormatSpec ? put(body.finish()) : put(e->is<JoinedStr>() ? "f" : "t", strRepr(body.finish()));
    }
    bool replacementField(JSString* text, int conversion, Expr* spec)
    {
        TRY(conversion < 0 || conversion == 'a' || conversion == 'r' || conversion == 's' || systemError("unknown f-value conversion kind"));
        return put(view(text).startsWith('{') ? "{ " : "{", text, conversion < 0 ? nullptr : format("!%c", conversion)) && (!spec || (put(":") && stringPart(spec, true))) && put("}");
    }
    static JSString* toStr(At at)
    {
        Unparser unparser;
        return unparser.put(at) ? unparser.finish() : nullptr;
    }
    bool put(At at)
    {
        static constexpr std::pair<const char*, int> binary[] = { { }, { " + ", PR_ARITH }, { " - ", PR_ARITH }, { " * ", PR_TERM }, { " @ ", PR_TERM }, { " / ", PR_TERM }, { " % ", PR_TERM }, { " ** ", PR_POWER },
            { " << ", PR_SHIFT }, { " >> ", PR_SHIFT }, { " | ", PR_EXPR }, { " ^ ", PR_BXOR }, { " & ", PR_BAND }, { " // ", PR_TERM } };
        static constexpr const char* unary[] = { "", "~", "not ", "+", "-" };
        static constexpr const char* comparisons[] = { "", " == ", " != ", " < ", " <= ", " > ", " >= ", " is ", " is not ", " in ", " not in " };
        Expr* e = TRY_OR(return true, at.expression);
        TRY(checkStack(" during compilation"));
#define CASE(Class, precedence, ...) case Kind::Class: { auto& n = viewAs<Class>(e); int own = precedence; return put(at.level > own ? "(" : "") && (__VA_ARGS__) && put(at.level > own ? ")" : ""); }
        switch (e->kind) {
        CASE(BoolOp, n.op == BoolOperator::And ? PR_AND : PR_OR, each(n.values.size(), own == PR_AND ? " and " : " or ", [&](ssize i) { return put(At { n.values[i], own + 1 }); }))
        CASE(BinOp, binary[static_cast<int>(n.op)].second, put(At { n.left, own + (own == PR_POWER) }, binary[static_cast<int>(n.op)].first, At { n.right, own + (own != PR_POWER) }))
        CASE(UnaryOp, n.op == UnaryOperator::Not ? PR_NOT : PR_FACTOR, put(unary[static_cast<int>(n.op)], At { n.operand, own }))
        CASE(Lambda, PR_TEST, put(n.args->args.size() + n.args->posonlyargs.size() ? "lambda " : "lambda", n.args, ": ", n.body))
        CASE(IfExp, PR_TEST, put(At { n.body, PR_OR }, " if ", At { n.test, PR_OR }, " else ", n.orelse))
        CASE(Dict, PR_ATOM, put("{") && each(n.values.size(), ", ", [&](ssize i) { return put(n.keys[i], n.keys[i] ? ": " : "**", At { n.values[i], n.keys[i] ? PR_TEST : PR_EXPR }); }) && put("}"))
        CASE(Set, PR_ATOM, put("{", n.elts, "}"))
        CASE(List, PR_ATOM, put("[", n.elts, "]"))
        CASE(Tuple, n.elts.isEmpty() ? -1 : PR_TUPLE, put(n.elts, n.elts.size() == 1 ? "," : ""))
        CASE(GeneratorExp, -1, put(n.elt, n.generators))
        CASE(ListComp, PR_ATOM, put("[", n.elt, n.generators, "]"))
        CASE(SetComp, PR_ATOM, put("{", n.elt, n.generators, "}"))
        CASE(DictComp, PR_ATOM, put(n.value ? "{" : "{**", n.key, n.value ? ": " : "", n.value, n.generators, "}"))
        CASE(Yield, -1, put(n.value ? "yield " : "yield", n.value))
        CASE(YieldFrom, -1, put("yield from ", n.value))
        CASE(Await, PR_AWAIT, put("await ", At { n.value, PR_ATOM }))
        CASE(Compare, PR_CMP, put(At { n.left, PR_EXPR }) && each(n.ops.size(), "", [&](ssize i) { return put(comparisons[static_cast<int>(n.ops[i])], At { n.comparators[i], PR_EXPR }); }))
        CASE(Call, PR_ATOM, put(At { n.func, PR_ATOM }) && (n.args.size() == 1 && n.keywords.isEmpty() && n.args[0]->is<GeneratorExp>() ? put(n.args[0]) : put("(", n.args, n.args.size() && n.keywords.size() ? ", " : "", n.keywords, ")")))
        CASE(Constant, PR_ATOM, n.value == ellipsis() ? put("...") : (!n.prefix || appendStr(n.prefix)) && constant(n.value))
        CASE(FormattedValue, PR_ATOM, replacementField(TRY(toStr({ n.value, PR_OR })), n.conversion, n.format_spec))
        CASE(Interpolation, PR_ATOM, replacementField(TRY(str(n.str)), n.conversion, n.format_spec))
        CASE(Attribute, PR_ATOM, put(At { n.value, PR_ATOM }, n.value->is<Constant>() && isExactInt(n.value->as<Constant>().value) ? " ." : ".", n.attr))
        CASE(Subscript, PR_ATOM, put(At { n.value, PR_ATOM }, "[", At { n.slice, PR_TUPLE }, "]"))
        CASE(Starred, PR_ATOM, put("*", At { n.value, PR_EXPR }))
        CASE(Slice, PR_ATOM, put(n.lower, ":", n.upper, n.step ? ":" : "", n.step))
        CASE(Name, PR_ATOM, put(n.id))
        CASE(NamedExpr, PR_TUPLE, put(At { n.target, PR_ATOM }, " := ", At { n.value, PR_ATOM }))
        default:
            return stringPart(e, false);
        }
#undef CASE
    }
};
JSString* unparse(Expr* expression) { return Unparser::toStr({ expression, PR_TEST }); }

} // namespace AST

INIT(AST)(JSValue self, const Args& args)
{
    PyType* type = typeOf(self);
    TRY(!AST::isAbstractType(type) || deprecationWarning("Instantiating abstract AST node class %T is deprecated. This will become an error in Python 3.20", self));
    JSValue fields = TRY(getAttr(type, ID(_fields)));
    ssize count = TRY(sequenceLength(fields));
    PySet* remaining = TRY(newSet(fields));
    if (count < args.size())
        return typeError("%.400s constructor takes at most %zd positional argument%s", type->shortName(), count, count == 1 ? "" : "s");
    for (ssize i = 0, mark = pool.size; i < args.size(); ++i, drainPool(mark)) {
        JSValue name = TRY(sequenceItem(fields, i));
        TRY(setAttr(self, name, args[i]) && remaining->discard(name));
    }
    for (ssize i = 0; i < args.keywordCount(); ++i) {
        JSValue name = args.keywords->at(i);
        bool isField = TRY(contains(fields, name));
        if (!TRY(isField ? remaining->discard(name) : contains(TRY(getAttr(type, ID(_attributes))), name)))
            return typeError(isField ? "%T got multiple values for argument %R" : "%T.__init__ got an unexpected keyword argument %R", self, name);
        TRY(setAttr(self, name, args.keywordValue(i)));
    }
    JSValue fieldTypes = TRY_OR(return true, remaining->size() ? TRY(getOptionalAttr(type, ID(_field_types))) : JSValue());
    PyList* missing = newList();
    FOR_EACH(name, fields) {
        if (!TRY(remaining->discard(name)))
            continue;
        JSValue fieldType = TRY(TRY(isDict(fieldTypes) ? asDict(fieldTypes)->find(name) : badInternalCall()) ?: typeError("Field %R is missing from %T._field_types", name, self));
        TRY(isExactly(fieldType, ty().Union) || (isExactly(fieldType, ty().GenericAlias) ? setAttr(self, name, newList())
            : fieldType == AST::entry(AST::Sorts, AST::Sort::Context) ? setAttr(self, name, asList(AST::entry(AST::Singletons, AST::Sort::Context))->at(0)) : missing->append(name)));
    }
    StrBuilder names;
    for (ssize left = count = missing->size(); left; --left)
        TRY(names.appendFormat(left == 1 ? "'%S'" : count == 2 ? "'%S' and " : left == 2 ? "'%S', and " : "'%S', ", missing->at(count - left)));
    return !count || typeError("%T.__init__ missing %d required positional argument%s: %U", self, count, count == 1 ? "" : "s", names.finish());
}

static bool appendNode(StrBuilder& builder, JSValue node, int depth)
{
    PoolScope poolScope;
    if (!isInstanceOf(node, TYPE(AST)))
        return builder.appendRepr(node);
    ReprGuard guard(node);
    if (depth <= 0 || guard.isRecursive)
        return builder.appendFormat("%s(...)", node);
    JSValue fields = TRY(getAttr(typeOf(node), ID(_fields)));
    builder.appendFormat("%s(", node);
    for (ssize i = 0, count = TRY(sequenceLength(fields)), mark = pool.size; i < count; ++i, drainPool(mark)) {
        JSValue name = TRY(sequenceItem(fields, i));
        JSValue value = TRY(getAttr(node, name));
        TRY(builder.appendFormat("%s%S=", i ? ", " : "", name));
        if (ssize size = isList(value) || isTuple(value) ? TRY(length(value)) : 0) {
            JSValue last = TRY(sequenceItem(value, size - 1));
            builder.append(isList(value) ? '[' : '(');
            TRY(appendNode(builder, TRY(sequenceItem(value, 0)), depth - 1) && (size == 1 || (builder.appendFormat(size > 2 ? ", ..., " : ", ") && appendNode(builder, last, depth - 1))));
            builder.append(isList(value) ? ']' : ')');
        } else
            TRY(appendNode(builder, value, depth - 1));
    }
    return builder.appendFormat(")");
}
SLOT(AST, tp_repr)(JSValue self)
{
    StrBuilder builder;
    return appendNode(builder, self, 3) ? builder.finish() : nullptr;
}
DEF(AST, __reduce__)(JSValue self)
{
    JSValue dict = TRY_OR(return tupleOf(typeOf(self), emptyTuple()), TRY(getOptionalAttr(self, ID(__dict__))));
    PyList* args = newList();
    FOR_EACH(name, TRY(getOptionalAttr(typeOf(self), ID(_fields))) ?: emptyTuple()) {
        if (!TRY(getOptionalItem(dict, name)) || !args->append(None))
            break;
    }
    return tupleOf(typeOf(self), args->toTuple(), dict);
}
DEF(AST, __replace__)(JSValue self, const Args& args)
{
    TRY(noPositional("__replace__", args));
    PyDict* payload = newDict();
    JSValue dict = TRY(getOptionalAttr(self, ID(__dict__))) ?: payload;
    for (JSString* group : { ID(_fields), ID(_attributes) }) {
        FOR_EACH(name, TRY(getOptionalAttr(typeOf(self), group)) ?: emptyTuple()) {
            if (JSValue value = TRY(getOptionalItem(dict, name)))
                TRY(payload->set(name, value));
        }
    }
    return payload->merge(TRY(args.keywordsAsDict())) ? apply(typeOf(self), { }, payload) : JSValue();
}
CONSTANT(AST, _fields, emptyTuple())
CONSTANT(AST, __match_args__, emptyTuple())
CONSTANT(AST, _attributes, emptyTuple())

PY_MODULE(ast, "_ast")(PyModule* module)
{
    module->add(TYPE(AST));
    ADD_CONSTANTS(module, PyCF_ALLOW_TOP_LEVEL_AWAIT, PyCF_ONLY_AST, PyCF_TYPE_COMMENTS, PyCF_OPTIMIZED_AST);
    return std::ranges::all_of(*AST::table(AST::AllTypes), [&](JSValue type) { return module->add(asType(type)); });
}
DEF(ast, _is_abstract)(JSValue type) { return newSet()->contains(type) ? pyBool(AST::isAbstractType(type)) : JSValue(); }

// _tokenize

struct PyTokenizer : PyObject {
    PY_CELL(PyTokenizer, PyObject)
    PY_FIELDS(JSValue, readline, JSString*, lastLine)
    std::unique_ptr<Lexer> lexer { makeUnique<Lexer>() };
    int lastLineNumber { 0 };
    ssize extraBytes { 0 }; // Before the last token, on its line.
    bool isDone { false };
};
PY_TYPE(TokenizerIter, "_tokenize.TokenizerIter", PyTokenizer, object)
NEW(TokenizerIter, "(readline, /, *, extra_tokens, encoding=<unrepresentable>)")(PyType* type, JSValue readline, bool extraTokens, const CString& encoding)
{
    auto* self = make<PyTokenizer>(type);
    self->lexer->setReadline(self->readline = readline, encoding);
    self->lexer->filename = STR("<string>");
    self->lexer->extraTokens = extraTokens;
    return self;
}
static Failure tokenizerError(Lexer& lexer)
{
    if (lexer.done == Lexer::EndOfFile)
        return raiseObject(ty().SyntaxError, tupleOf(STR("unexpected EOF in multi-line statement"), tupleOf(lexer.filename, pyInt(lexer.lineno), pyInt(std::max<ssize>(lexer.inp - lexer.buf, 0)), None, pyInt(lexer.lineno), None))), currentError()->args = currentError()->args->slice(0, 1), Failure { };
    auto [type, message] = lexer.done == Lexer::Dedent ? std::pair { ty().IndentationError, "unindent does not match any outer indentation level" } : lexer.done == Lexer::TabSpace ? std::pair { ty().TabError, "inconsistent use of tabs and spaces in indentation" }
        : lexer.done == Lexer::TooDeep ? std::pair { ty().IndentationError, "too many levels of indentation" }
        : std::pair { ty().SyntaxError, lexer.done == Lexer::LineContinuation ? "unexpected character after line continuation character" : "unknown tokenization error" };
    JSString* line = newStr(std::string_view(lexer.buf, lexer.inp - 1));
    return raiseObject(type, tupleOf(newStr(message), tupleOf(lexer.filename, pyInt(lexer.lineno), pyInt(strLength(line) + 1), line, None, None)));
}
SLOT(TokenizerIter, tp_iternext)(PyTokenizer* self)
{
    Lexer& lexer = *self->lexer;
    RawToken token;
    T type = lexer.next(token);
    if (type == T::ERRORTOKEN || std::exchange(self->isDone, self->isDone || type == T::ENDMARKER))
        return type != T::ERRORTOKEN ? raise(ty().StopIteration, "EOF") : hasError() ? Failure { } : tokenizerError(lexer);
    JSString* text = token.start && token.end ? TRY(decodeUTF8(bytesOf(token.text()))) : emptyStr();
    int endLine = lexer.lineno;
    if (lexer.extraTokens && (type == T::ENDMARKER || (type == T::DEDENT && lexer.done == Lexer::EndOfFile)))
        return tupleOf(pyInt(static_cast<int>(type)), text, tupleOf(pyInt(endLine + 1), pyInt(0)), tupleOf(pyInt(endLine + 1), pyInt(0)), emptyStr());
    const char* lineStart = isStringLiteral(type) ? lexer.multiLineStart : lexer.lineStart;
    int line = isStringLiteral(type) ? lexer.firstLineno : endLine;
    auto extraBytesIn = [](const char* start, const char* end) { return std::count_if(start, end, [](char c) { return (c & 0xc0) == 0x80; }); };
    bool hasStart = token.start && token.start >= lineStart;
    if (std::exchange(self->lastLineNumber, line) != endLine) {
        self->lastLine = newStr(std::string_view(lineStart, lexer.inp - (lexer.inp > lineStart && lexer.implicitNewline)));
        self->extraBytes = hasStart ? extraBytesIn(lineStart, token.start) : 0;
    }
    TRY(!!self->lastLine);
    ssize column = hasStart ? token.start - lineStart - self->extraBytes : -1;
    ssize endColumn = -1;
    if (token.end && token.end >= lexer.lineStart) {
        ssize extra = extraBytesIn(line == endLine ? token.start : lexer.lineStart, token.end);
        endColumn = (line == endLine ? column + (token.end - token.start) : token.end - lexer.lineStart) - extra;
        self->extraBytes += extra;
    }
    if (lexer.extraTokens && type > T::DEDENT && type < T::OP)
        type = T::OP;
    else if (lexer.extraTokens && (type == T::NEWLINE || type == T::NL)) {
        text = lexer.implicitNewline == (type == T::NEWLINE) ? text : type == T::NL ? emptyStr() : *lexer.start == '\r' ? STR("\r\n") : STR("\n");
        endColumn += type == T::NEWLINE;
    }
    return tupleOf(pyInt(static_cast<int>(type)), text, tupleOf(pyInt(line), pyInt(column)), tupleOf(pyInt(endLine), pyInt(endColumn)), self->lastLine);
}
PY_MODULE(tokenize, "_tokenize")(PyModule* module) { return module->add(TYPE(TokenizerIter)); }

// _symtable

struct PySymbolTableEntry : PyObject {
    PY_CELL(PySymbolTableEntry, PyObject)
    PY_FIELDS(JSValue, id, JSString*, name, PyDict*, symbols, PyList*, varnames, PyList*, children)
    int nested;
    int kind;
    int lineno;
};
PY_TYPE(symtable_entry, "symtable entry", PySymbolTableEntry, object)
SLOT(symtable_entry, tp_repr)(PySymbolTableEntry* self) { return format("<symtable entry %U(%R), line %d>", self->name, self->id, self->lineno); }
MEMBER(symtable_entry, id, id)
MEMBER(symtable_entry, name, name)
MEMBER(symtable_entry, symbols, symbols)
MEMBER(symtable_entry, varnames, varnames)
MEMBER(symtable_entry, children, children)
MEMBER(symtable_entry, nested, nested)
MEMBER(symtable_entry, type, kind)
MEMBER(symtable_entry, lineno, lineno)
static JSValue describe(Block& block)
{
    auto* self = make<PySymbolTableEntry>(TYPE(symtable_entry));
    self->id = pyInt(std::bit_cast<uintptr_t>(block.key));
    self->name = block.name;
    self->symbols = newDict();
    for (auto [name, flags] : block.symbols)
        self->symbols->set(name, pyInt(flags));
    self->varnames = newList(spanReinterpretCast<const JSValue>(block.varnames.span()));
    self->children = newList();
    for (Block* child : block.children)
        self->children->append(describe(*child));
    self->nested = block.nested;
    self->kind = block.type;
    self->lineno = block.location.lineno;
    return self;
}
PY_MODULE(symtable, "_symtable")(PyModule* module)
{
    return addConstants(module, "USE,DEF_GLOBAL,DEF_NONLOCAL,DEF_LOCAL,DEF_PARAM,DEF_TYPE_PARAM,DEF_FREE_CLASS,DEF_IMPORT,DEF_BOUND,DEF_ANNOT,DEF_COMP_ITER,DEF_COMP_CELL,TYPE_FUNCTION,TYPE_CLASS,TYPE_MODULE,TYPE_ANNOTATION,"
        "TYPE_TYPE_ALIAS,TYPE_TYPE_PARAMETERS,TYPE_TYPE_VARIABLE,LOCAL,GLOBAL_EXPLICIT,GLOBAL_IMPLICIT,FREE,CELL,SCOPE_OFF,SCOPE_MASK", { Use, DefGlobal, DefNonlocal, DefLocal, DefParam, DefTypeParam, DefFreeClass, DefImport,
        DefBound, DefAnnotated, DefComprehensionIterator, DefComprehensionCell, 0, 1, 2, 3, 4, 5, 6, Local, GlobalExplicit, GlobalImplicit, Free, Cell, scopeOffset, scopeMask });
}
DEF(symtable, symtable)(JSValue source, DecodedPath filename, const CString& mode, JSValue module)
{
    int flags = PyCF_SOURCE_IS_UTF8;
    PyBytes* text = TRY(sourceAsBytes(source, "symtable", "string or bytes", flags));
    if (mode != "exec" && mode != "eval" && mode != "single")
        return valueError("symtable() arg 3 must be 'exec' or 'eval' or 'single'");
    if (!isNone(module) && !isStr(module))
        return typeError("symtable() argument 'module' must be str or None, not %T", module);
    AST::Arena arena;
    SymbolTable table;
    AST::Root* root = TRY(parse(arena, textOf(text->span()), mode == "exec" ? StartRule::File : mode == "eval" ? StartRule::Eval : StartRule::Single, filename, flags, 15, unlessNone(module)));
    return table.build(root, arena, filename, TRY(futureFeatures(root, filename))) ? describe(*table.top) : JSValue();
}

// _opcode

static JSValue hasFlag(int opcode, int flag)
{
    switch (opcode) {
#define CASE(number, flags, base) case number: return pyBool((IsValid | flags) & flag);
    FOR_EACH_PY_SPECIALIZED_OPCODE(CASE)
#undef CASE
    default:
        return pyBool(isValidIndex(opcode, opcodeLimit) && (opcodeTables.flags[opcode] & flag));
    }
}
PY_MODULE(opcode, "_opcode")(PyModule* module) { return module->add("ENABLE_SPECIALIZATION", 0); }
std::optional<int> stackEffectOf(int opcode, int argument, bool jumps)
{
    static constexpr uint8_t instrumented[] = { 9, 28, 10, 68, 25, 76, 26, 102, 99, 100, 101, 128, 33, 119, 66, 95, 50, 53, 4, 74, 25, 25, 25 };
    auto op = static_cast<Op>(opcode >= 233 && opcode < 256 ? instrumented[opcode - 233] : opcode);
    TRY(isValidIndex(opcode, opcodeLimit) && has(op, IsValid));
    auto [popped, pushed] = stackEffect(op, argument);
    TRY(popped >= 0 && pushed >= 0);
    return isBlockPush(op) && !jumps ? 0 : pushed - popped;
}
DEF(opcode, stack_effect)(int opcode, std::optional<long> oparg, JSValue jump)
{
    if (!isNone(jump) && !jump.isBoolean())
        return valueError("stack_effect: jump must be False, True or None");
    return pyInt(TRY_OR(return valueError("invalid opcode or oparg"), stackEffectOf(opcode, oparg.value_or(0), !jump.isFalse())));
}
DEF(opcode, is_valid)(int opcode) { return hasFlag(opcode, IsValid); }
DEF(opcode, has_arg)(int opcode) { return hasFlag(opcode, HasArg); }
DEF(opcode, has_const)(int opcode) { return hasFlag(opcode, HasConst); }
DEF(opcode, has_name)(int opcode) { return hasFlag(opcode, HasName); }
DEF(opcode, has_jump)(int opcode) { return hasFlag(opcode, HasJump); }
DEF(opcode, has_free)(int opcode) { return hasFlag(opcode, HasFree); }
DEF(opcode, has_local)(int opcode) { return hasFlag(opcode, HasLocal); }
DEF(opcode, has_exc)(int opcode) { return pyBool(isValidIndex(opcode, opcodeLimit) && isBlockPush(static_cast<Op>(opcode))); }
DEF(opcode, get_specialization_stats)() { return None; }
DEF(opcode, get_nb_ops)()
{
    PyList* result = newList();
    for (bool isInPlace : { false, true }) {
        for (auto [name, symbol] : { std::pair { "ADD", "+" }, { "AND", "&" }, { "FLOOR_DIVIDE", "//" }, { "LSHIFT", "<<" }, { "MATRIX_MULTIPLY", "@" }, { "MULTIPLY", "*" }, { "REMAINDER", "%" }, { "OR", "|" }, { "POWER", "**" },
            { "RSHIFT", ">>" }, { "SUBTRACT", "-" }, { "TRUE_DIVIDE", "/" }, { "XOR", "^" } })
            result->append(tupleOf(format(isInPlace ? "NB_INPLACE_%s" : "NB_%s", name), format(isInPlace ? "%s=" : "%s", symbol)));
    }
    result->append(tupleOf(ID(NB_SUBSCR), STR("[]")));
    return result;
}
DEF(opcode, get_intrinsic1_descs)()
{
    return split(newStr("INTRINSIC_1_INVALID INTRINSIC_PRINT INTRINSIC_IMPORT_STAR INTRINSIC_STOPITERATION_ERROR INTRINSIC_ASYNC_GEN_WRAP INTRINSIC_UNARY_POSITIVE INTRINSIC_LIST_TO_TUPLE INTRINSIC_TYPEVAR "
        "INTRINSIC_PARAMSPEC INTRINSIC_TYPEVARTUPLE INTRINSIC_SUBSCRIPT_GENERIC INTRINSIC_TYPEALIAS"), nullptr);
}
DEF(opcode, get_intrinsic2_descs)()
{
    return split(newStr("INTRINSIC_2_INVALID INTRINSIC_PREP_RERAISE_STAR INTRINSIC_TYPEVAR_WITH_BOUND INTRINSIC_TYPEVAR_WITH_CONSTRAINTS INTRINSIC_SET_FUNCTION_TYPE_PARAMS INTRINSIC_SET_TYPEPARAM_DEFAULT"), nullptr);
}
DEF(opcode, get_special_method_names)() { return listOf(ID(__enter__), ID(__exit__), ID(__aenter__), ID(__aexit__)); }
DEF(opcode, get_executor)(JSValue code, int) { return isCode(code) ? runtimeError("Executors are not available in this build") : typeError("expected a code object, not '%.100s'", code); }

#include "PyAST.inc"

} // namespace JSC::Py
