#!/usr/bin/env python3
# Python.gram + Tokens -> PyTokens.h, PyGrammarRules.h (the rule functions; included by PyParser.cpp only).
import re
import sys

grammar_path, tokens_path, tokens_out, rules_out = sys.argv[1:]

token_names, exact = [], {}
for line in open(tokens_path):
    pieces = line.split('#')[0].split() if not line.startswith('#') else []
    if pieces:
        token_names.append(pieces[0])
        if len(pieces) > 1:
            exact[pieces[1][1:-1]] = pieces[0]

text = open(grammar_path).read()
text = re.sub(r"@trailer '''.*?'''", '', text, flags=re.S)


def lex(text):
    i = 0
    pattern = re.compile(r'''(?P<space>[ \t]+|\#[^\n]*)|(?P<nl>\n)|(?P<name>\w+)|(?P<string>'[^']*'|"[^"]*")|(?P<op>&&|[][():|=&!~?*+.])''')
    while i < len(text):
        if text[i] == '{':
            depth, j = 0, i
            while True:
                if text[j] == '"':
                    j += 1
                    while text[j] != '"':
                        j += 2 if text[j] == '\\' else 1
                depth += (text[j] == '{') - (text[j] == '}')
                j += 1
                if not depth:
                    break
            yield 'action', ' '.join(text[i + 1:j - 1].split('\n')).strip()
            i = j
            continue
        m = pattern.match(text, i)
        if m.lastgroup == 'name' and (i == 0 or text[i - 1] == '\n'):
            yield 'rule', m.group()
        elif m.lastgroup not in ('space', 'nl'):
            yield m.lastgroup, m.group()
        i = m.end()
    yield 'end', ''


tokens = list(lex(text))
position = 0


def peek(value=None, ahead=0):
    kind, v = tokens[position + ahead]
    return (kind == 'op' and v == value) if value else kind


def take(value=None):
    global position
    assert not value or peek(value), (value, tokens[position - 3:position + 3])
    position += 1
    return tokens[position - 1][1]


def parse_type():
    take('[')
    result = take()
    if peek('*'):
        result += take()
    take(']')
    return result


# item: (kind, payload...). alt: (list of (name, type, item), action).
def parse_alts():
    if peek('|'):
        take()
    alts = [parse_alt()]
    while peek('|'):
        take()
        alts.append(parse_alt())
    return alts


def parse_alt():
    items = []
    while peek() not in ('rule', 'end', 'action') and not (peek('|') or peek(')') or peek(']')):
        name = type_ = None
        if peek() == 'name' and peek('=', 1):
            name = take()
            take('=')
        elif peek() == 'name' and peek('[', 1) and (peek('=', 4) and peek(']', 3) or peek('=', 5) and peek(']', 4) and peek('*', 3)):
            name = take()
            type_ = parse_type()
            take('=')
        items.append((name, type_, parse_item()))
    return items, take() if peek() == 'action' else None


def parse_item():
    for op, kind in (('&&', 'forced'), ('&', 'positive'), ('!', 'negative')):
        if peek(op):
            take()
            return kind, parse_atom()
    if peek('~'):
        take()
        return ('cut',)
    if peek('['):
        take()
        alts = parse_alts()
        take(']')
        return 'optional', ('group', alts)
    atom = parse_atom()
    if peek('.'):
        take()
        element = parse_atom()
        take('+')
        return 'gather', atom, element
    for op, kind in (('?', 'optional'), ('*', 'repeat0'), ('+', 'repeat1')):
        if peek(op):
            take()
            return kind, atom
    return atom


keywords, soft_keywords = [], []


def parse_atom():
    if peek('('):
        take()
        alts = parse_alts()
        take(')')
        return 'group', alts
    kind = peek()
    value = take()
    if kind == 'name':
        return ('token', value) if value in token_names else ('rule', value)
    word = value[1:-1]
    if not re.match(r'[a-zA-Z_]\w*$', word):
        return 'token', exact[word], word
    if value[0] == '"':
        if word not in soft_keywords:
            soft_keywords.append(word)
        return 'soft', word
    if word not in keywords:
        keywords.append(word)
    return 'token', 'KW_' + word, word


rules = {}
while peek() != 'end':
    name = take()
    type_ = parse_type() if peek('[') else None
    memo = peek('(')
    if memo:
        take(), take(), take()
    take(':')
    rules[name] = dict(name=name, type=type_, memo=memo, alts=parse_alts(), kind='rule')

all_tokens = token_names + ['KW_' + k for k in keywords]
token_index = {t: i for i, t in enumerate(all_tokens)}
assert len(all_tokens) <= 128

# Groups, repeats and gathers become rules of their own.
artificial = {}


def lower(item):
    kind = item[0]
    if kind in ('forced', 'positive', 'negative', 'optional'):
        return kind, lower(item[1])
    if kind == 'group':
        alts = item[1]
        if len(alts) == 1 and len(alts[0][0]) == 1 and not alts[0][1]:
            return lower(alts[0][0][0][2])
    if kind not in ('group', 'repeat0', 'repeat1', 'gather'):
        return item
    key = repr(item)
    if key not in artificial:
        name = '%s_%d' % (kind, len(artificial))
        artificial[key] = name
        rule = dict(name=name, type=None if kind == 'group' else 'asdl_seq*', memo=False, kind=kind)
        rules[name] = rule
        if kind == 'group':
            rule['alts'] = lower_alts(item[1])
        else:
            rule['element'] = lower(item[-1])
            rule['separator'] = item[1] if kind == 'gather' else None
    return 'rule', artificial[key]


def lower_alts(alts):
    return [([(n, t, lower(i)) for n, t, i in items], action, len(items) == 1 and items[0][2][0] == 'rule' and items[0][2][1].startswith('invalid_')) for items, action in alts]


for rule in list(rules.values()):
    rule['alts'] = lower_alts(rule['alts'])

# The tokens an item can start with. ANY: it may match nothing, or do something even when it fails.
ANY = frozenset(all_tokens)
first = {name: frozenset() for name in rules}


def first_of_item(item):
    """Returns (tokens, nullable)."""
    kind = item[0]
    if kind == 'token':
        return frozenset(['NAME' if item[1] == 'SOFT_KEYWORD' else item[1]]), False
    if kind == 'soft':
        return frozenset(['NAME']), False
    if kind == 'rule':
        return first[item[1]], rules[item[1]]['kind'] == 'repeat0'
    if kind == 'optional' or kind == 'negative':
        return first_of_item(item[1])[0], True
    if kind == 'positive':
        return first_of_item(item[1])
    return ANY, False


def first_of_alt(items):
    result = frozenset()
    for _, _, item in items:
        tokens_, nullable = first_of_item(item)
        result |= tokens_
        if not nullable:
            return result
    return ANY


changed = True
while changed:
    changed = False
    for name, rule in rules.items():
        if 'alts' in rule:
            new = frozenset().union(*(first_of_alt(alt[0]) for alt in rule['alts']))
        else:
            new = first_of_item(rule['element'])[0]
        if new != first[name]:
            first[name] = new
            changed = True


def leading_rules(rule):
    result = set()
    for items, _, _ in rule.get('alts', [([(None, None, rule.get('element'))], None, None)]):
        for _, _, item in items:
            inner = item[1] if item[0] == 'optional' else item
            if inner[0] == 'rule':
                result.add(inner[1])
            if item[0] not in ('positive', 'negative', 'cut') and not first_of_item(item)[1]:
                break
    return result


def reaches(start, target, banned):
    seen, stack = set(), list(leading_rules(rules[start]))
    while stack:
        name = stack.pop()
        if name == target:
            return True
        if name not in seen and name not in banned:
            seen.add(name)
            stack.extend(leading_rules(rules[name]))
    return False


leaders = set()
for name in sorted(rules):
    if reaches(name, name, leaders):
        leaders.add(name)

types = {'Token*': 'Token*', 'void*': 'Any'}


def cpp_type(type_):
    if not type_:
        return 'Any'
    return 'SeqData*' if type_.startswith('asdl_') else types.get(type_, type_)


def call(item):
    """Returns (expression, type)."""
    kind = item[0]
    if kind == 'token':
        special = {'NAME': 'p->nameToken()', 'NUMBER': 'p->numberToken()', 'SOFT_KEYWORD': 'p->softKeywordToken()'}
        if item[1] in special:
            return special[item[1]], 'expr_ty'
        return 'p->expect(T::%s)' % item[1], 'Token*'
    if kind == 'soft':
        return 'p->expectSoftKeyword("%s")' % item[1], 'expr_ty'
    if kind == 'forced':
        return 'p->expectForced(T::%s, "%s")' % (item[1][1], item[1][2]), 'Token*'
    assert kind == 'rule', item
    return '%s_rule(p)' % item[1], rules[item[1]]['type']


def mask(tokens_):
    bits = sum(1 << token_index[t] for t in tokens_)
    return 'TokenSet { 0x%xULL, 0x%xULL }' % (bits & (2 ** 64 - 1), bits >> 64)


def only_tokens(item):
    if item[0] == 'token':
        return item[1] not in ('NUMBER', 'SOFT_KEYWORD')
    rule = rules.get(item[1]) if item[0] == 'rule' else None
    return bool(rule) and 'alts' in rule and all(len(items) == 1 and not action and items[0][2][0] == 'token' and only_tokens(items[0][2]) for items, action, _ in rule['alts'])


node_names = {'Expr': 'ExprStmt', 'alias': 'Alias', 'arg': 'Arg', 'keyword': 'Keyword', 'withitem': 'WithItem', 'match_case': 'MatchCase', 'comprehension': 'Comprehension'}


def translate(action):
    pieces = re.split(r'("(?:\\.|[^"\\])*")', action)
    for i in range(0, len(pieces), 2):
        s = pieces[i]
        s = re.sub(r'->v\.(\w+)\.', r'->as<\1>().', s)
        s = re.sub(r'_PyAST_(\w+)', lambda m: 'make' + node_names.get(m.group(1), m.group(1)), s)
        s = re.sub(r'(\w+)_kind\b', r'Kind::\1', s)
        s = re.sub(r'asdl_(\w+_)?seq\s*\*', 'SeqData*', s)
        s = re.sub(r'_PyPegen_(\w+)', lambda m: re.sub(r'_(\w)', lambda n: n.group(1).upper(), m.group(1)), s)
        pieces[i] = re.sub(r'\s+', ' ', re.sub(r'\bNULL\b', 'nullptr', s).replace('PyBytes_AS_STRING(a->bytes)', 'a->text()'))
    return ''.join(pieces)


out = ['// Generated by generate_parser.py.', '']
memoized = [n for n, r in rules.items() if r['memo'] or n in leaders]
out.append('enum class Memoized : uint8_t { %s };' % ', '.join(memoized))
for name in rules:
    out.append('[[maybe_unused]] static void* %s_rule(Parser*);' % name)
out.append('#include "PyFastRules.h"')


def emit_alt(rule, items, action, invalid):
    guards = ['p->callInvalidRules'] if invalid else []
    tokens_ = first_of_alt(items)
    if tokens_ != ANY and items[0][2][0] != 'token':
        guards.append('%s.contains(next)' % mask(tokens_))
    out.append('    %s{' % ('if (%s) ' % ' && '.join(guards) if guards else ''))
    conditions, variables, has_cut = [], [], False
    for index, (name, type_, item) in enumerate(items):
        kind = item[0]
        if kind == 'cut':
            has_cut = True
            conditions.append('(cut = true)')
            continue
        if kind in ('positive', 'negative'):
            bang = '!' if kind == 'negative' else ''
            if only_tokens(item[1]):
                conditions.append('%sp->nextIsIn(%s)' % (bang, mask(first_of_item(item[1])[0])))
            else:
                conditions.append('%sLOOKAHEAD(%s)' % (bang, call(item[1])[0]))
            continue
        expression, inferred = call(item[1] if kind == 'optional' else item)
        if not name or name in variables:
            name = 'item%d' % index
        variables.append(name)
        variable_type = cpp_type(type_ or inferred)
        out.append('        [[maybe_unused]] %s %s;' % (variable_type, name))
        assignment = '%s = (%s)%s' % (name, variable_type, expression)
        conditions.append('(%s, !p->failed)' % assignment if kind == 'optional' else '(%s)' % assignment)
    if has_cut:
        out.append('        bool cut = false;')
    out.append('        if (%s) {' % '\n            && '.join(conditions))
    if action:
        if 'EXTRA' in action:
            out.append('            Location location = p->locationFrom(mark);')
        out.append('            result = erase(%s);' % translate(action))
        out.append('            if ((!result || p->failed) && p->hasError())\n                return p->fail();')
    else:
        out.append('            result = erase(%s);' % (variables[0] if len(variables) == 1 else 'dummyName(p)'))
    out.append('            goto done;\n        }')
    out.append('        p->mark = mark;')
    out.append('        if (%sp->failed)\n            return nullptr;' % ('cut || ' if has_cut else ''))
    out.append('    }')


fast = set(re.findall(r'static void\* (\w+)_fast\(', open(grammar_path.rsplit('/', 2)[0] + '/PyFastRules.h').read()))

for name, rule in rules.items():
    kind = rule['kind']
    function = name + '_rule'
    prologue = '    if (p->useFastRules)\n        return %s_fast(p);\n' % name if name in fast else ''
    if name in leaders:
        out.append('static void* %s_raw(Parser*);' % name)
        out.append('static void* %s(Parser* p)\n{\n%s    return p->growLeftRecursion(static_cast<uint8_t>(Memoized::%s), %s_raw);\n}' % (function, prologue, name, name))
        function = name + '_raw'
        prologue = ''
    out.append('%sstatic void* %s(Parser* p)\n{\n%s    ENTER_RULE();' % ('COLD_RULE ' if name.startswith('invalid_') else '', function, prologue))
    if kind in ('repeat0', 'repeat1', 'gather'):
        element = call(rule['element'])[0]
        out.append('    Vector<void*, 8> children;\n    unsigned mark = p->mark;')
        condition = '(children.isEmpty() || %s) && ' % call(rule['separator'])[0] if kind == 'gather' else ''
        tokens_ = first_of_item(rule['element'])[0]
        if tokens_ != ANY and rule['element'][0] == 'rule':
            condition += 'p->nextIsIn(%s) && ' % mask(tokens_)
        out.append('    for (void* child; %s(child = %s); mark = p->mark)\n        children.append(child);' % (condition, element))
        out.append('    p->mark = mark;')
        if kind != 'repeat0':
            out.append('    if (children.isEmpty()%s)\n        return nullptr;' % (' || p->failed' if kind == 'repeat1' else ''))
        out.append('    return p->arena.sequence(children.span());\n}')
        continue
    if name.endswith('_without_invalid'):
        out.append('    SetForScope withoutInvalid(p->callInvalidRules, false);')
    out.append('    void* result = nullptr;')
    if rule['memo'] and name not in leaders:
        out.append('    if (p->isMemoized(static_cast<uint8_t>(Memoized::%s), result))\n        return result;' % name)
    out.append('    unsigned mark = p->mark;\n    if (!p->ensureNextToken())\n        return nullptr;\n    [[maybe_unused]] T next = p->types[mark];')
    for items, action, invalid in rule['alts']:
        emit_alt(rule, items, action, invalid)
    out.append('done:')
    if rule['memo'] and name not in leaders:
        out.append('    p->insertMemo(mark, static_cast<uint8_t>(Memoized::%s), result);' % name)
    out.append('    return result;\n}')
open(rules_out, 'w').write('\n'.join(out) + '\n')

out = ['// Generated by generate_parser.py.', '#pragma once', '', 'namespace JSC::Py {', '']
out.append('enum class T : uint8_t {\n    %s\n};' % ',\n    '.join(all_tokens))
out.append('#define FOR_EACH_PY_KEYWORD(macro) %s' % ' '.join('macro("%s", KW_%s)' % (k, k) for k in keywords))
out.append('#define FOR_EACH_PY_SOFT_KEYWORD(macro) %s' % ' '.join('macro("%s")' % k for k in soft_keywords))
for length, function in ((1, 'oneCharToken(int a)'), (2, 'twoCharToken(int a, int b)'), (3, 'threeCharToken(int a, int b, int c)')):
    out.append('inline T %s\n{\n    switch (%s) {' % (function, ' | '.join('((%s & 0xff) << %d)' % ('abc'[i], 8 * i) for i in range(length))))
    for spelling, name in list(exact.items()) + [('<>', 'NOTEQUAL')]:
        if len(spelling) == length:
            out.append('    case 0x%x: return T::%s;' % (sum(ord(c) << (8 * i) for i, c in enumerate(spelling)), name))
    out.append('    }\n    return T::OP;\n}')
out.append('\n} // namespace JSC::Py')
open(tokens_out, 'w').write('\n'.join(out) + '\n')
