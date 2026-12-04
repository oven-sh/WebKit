#!/usr/bin/env python3
# Docs.json + the markers of PyDefinitions.h in X.cpp -> X.inc: argument parsing and the tables of types and modules.
import json
import os
import re
import sys

docs = json.load(open(sys.argv[1]))
out_dir = sys.argv[2]
MARKER = re.compile(r'^(PY_TYPE|PY_STRUCT|PY_MODULE|DEF|CLASSMETHOD|STATICMETHOD|NEW|INIT|CALL|GETTER|SETTER|SLOT|USE_SLOT|MEMBER|ALIAS|SHARE|USE_GETSET|USE_METHOD|CONSTANT|PY_MACROS|ONLY_WRITES)\(', re.M)
# What a type gets without asking if the reference implementation defines the special method.
GENERIC_SLOTS = [('__getattribute__', 'tp_getattro', 'genericGetAttr'), ('__setattr__', 'tp_setattro', 'genericSetAttr'), ('__new__', 'tp_new', 'genericNew'), ('__iter__', 'tp_iter', 'selfIter')]
INTEGERS = {'ssize': 'ssize_t', 'long': 'long', 'int64_t': 'long long', 'size_t': 'size_t', 'unsigned long': 'unsigned long', 'uint64_t': 'unsigned long long'}


def quote(text):
    if text is None:
        return 'nullptr'
    return '"' + ''.join(chr(b) if 32 <= b < 127 and chr(b) not in '"\\?' else '\\n' if b == 10 else '\\%03o' % b for b in text.encode()) + '"'


def group(text, i):
    """The comma separated pieces of the parenthesized group at i, and the index after it."""
    pieces, depth, start = [], 0, i + 1
    while True:
        c = text[i]
        if c in '"\'':
            i += 1
            while text[i] != c:
                i += 2 if text[i] == '\\' else 1
        depth += (c in '(<{[') - (c in ')>}]')
        if not depth or (depth == 1 and c == ','):
            pieces.append(text[start:i].strip())
            start = i + 1
        i += 1
        if not depth:
            return [p for p in pieces if p], i


def conditions(text):
    """For each line, the #if condition it is under."""
    stack, result = [], []
    for line in text.split('\n'):
        m = re.match(r'\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b\s*(.*)', line)
        if m:
            kind, rest = m.groups()
            if kind.startswith('if'):
                stack.append([{'ifdef': 'defined(%s)', 'ifndef': '!defined(%s)', 'if': '(%s)'}[kind] % rest])
            elif kind == 'endif':
                stack.pop()
            else:
                stack[-1] = stack[-1][:-1] + ['!' + stack[-1][-1], '(%s)' % (rest if kind == 'elif' else '1')]
        result.append(' && '.join(c for level in stack for c in level))
    return result


def guarded(condition, code):
    return '#if %s\n%s\n#endif' % (condition, code) if condition else code


def default_value(cpp_type, value):
    if value == '<unrepresentable>' or cpp_type.startswith(('std::optional', 'Opt<')):
        return '{ }'
    if cpp_type in ('JSValue', 'JSString*', 'Str', 'PyTuple*'):
        if value[0] == "'":
            return 'STR(%s)' % quote(eval(value))
        if value == 'None' and cpp_type != 'JSValue':
            return '{ }'
        return {'None': 'None', 'True': 'True', 'False': 'False', '()': 'emptyTuple()', "b''": 'emptyBytes()'}.get(value) or ('pyFloat(%s)' if '.' in value else 'pyInt(%s)') % value
    if value[0] == "'" or value[:2] == "b'":
        text = eval(value.lstrip('b'))
        return str(ord(text)) if cpp_type in ('char32_t', 'char') else quote(text) if value[0] == "'" else '{ }'
    return {'None': '{ }', 'True': 'true', 'False': 'false', 'sys.maxsize': 'ssizeMax'}.get(value, value)


def wrapper(symbol, owner, function, kind, display_name, signature, parameters, is_module, style):
    """Native function `symbol` that parses its arguments and calls `function`."""
    result = 'bool' if kind == 'INIT' else 'JSValue'
    head = 'static %s %s([[maybe_unused]] %s self, [[maybe_unused]] const Args& args)\n{\n' % (result, symbol, 'PyType*' if kind == 'NEW' else 'JSValue')
    parsed = []
    for parameter in parameters:
        m = re.match(r'(.*?[\w>*&])(?:\s+(\w+))?\s*(?:/\*\s*=\s*(.*?)\s*\*/|=\s*(.*))?$', parameter, re.S)
        cpp_type = m.group(1) + ' ' + m.group(2) if m.group(1) == 'unsigned' and m.group(2) in ('long', 'short') else m.group(1)
        parsed.append((cpp_type, m.group(3) or m.group(4)))
    arguments = []
    if (not is_module and kind != 'STATICMETHOD') or (parsed and parsed[0][0] in ('PyModule*', 'JSObject*') and is_module):
        head += '    TRY_KEEPING(checkSelf<%s>(self));\n' % parsed[0][0]
        arguments.append('castSelf<%s>(self)' % parsed.pop(0)[0])
    if [p[0] for p in parsed] == ['const Args&']:
        is_positional = style.split(':')[0].endswith('Tuple') or signature and re.search(r'/(, \*\w+)?\)$', signature)
        return head + '    return %s(%s);\n}' % (function, ', '.join(arguments + ['args'])), 'Positional' if is_positional else 'Generic'
    if [p[0] for p in parsed] == ['Values'] and '*' not in (signature or ''):
        signature = '(/, *args)'
    assert signature is not None, 'no signature for ' + symbol
    prefix, signature = signature[:signature.index('(')], signature[signature.index('('):]
    style, _, shown = (prefix if ':' in prefix else style.replace('Usual', 'UnpackTuple') if kind in ('NEW', 'INIT') else style).partition(':')
    display_name = prefix.rpartition(':')[2] or shown or display_name
    names, defaults, positional_only, max_positional, varargs, varkeywords = [], [], 0, None, False, False
    order = []
    for piece in group(re.sub(r'\[, *(\w+)', r', \1=<unrepresentable>', signature).replace(']', ''), 0)[0]:
        if piece[0] == '$':
            continue
        if piece == '/':
            positional_only = len(names)
        elif piece.startswith('**'):
            varkeywords = True
            order.append('args.onlyKeywords()')
        elif piece[0] == '*':
            max_positional = len(names)
            varargs = len(piece) > 1
            if varargs:
                order.append('args.positional().subspan(std::min<size_t>(args.size(), %d))' % len(names))
        else:
            name, _, default = piece.partition('=')
            order.append(len(names))
            names.append(name)
            defaults.append(default)
    assert len(order) == len(parsed), '%s: %s does not match the C++ parameters' % (symbol, signature)
    if max_positional is None:
        max_positional = len(names)
    min_positional = sum(not d for d in defaults[:max_positional])
    convention = 'Positional' if positional_only == len(names) and not varkeywords else 'Generic'
    if kind not in ('NEW', 'INIT', 'CALL') and positional_only == len(names) == min_positional <= 1 and not varargs and not varkeywords and style in ('Usual', 'DefiningClass'):
        convention = 'OneArgument' if names else 'NoArguments'
    body = '    static constexpr const char* names[] = { %s };\n' % ', '.join([quote(n) for n in names] + ['nullptr'])
    body += '    static constexpr Signature signature { %s, names, %d, %d, %d, %d, %d, %s, %s, MethodDef::%s };\n' % (
        quote(None if shown == 'function' != owner else display_name), len(names), positional_only, min_positional, max_positional, sum(not d for d in defaults[max_positional:]), str(varargs).lower(), str(varkeywords).lower(),
        style if names or kind not in ('NEW', 'INIT') else 'UnpackTuple')
    if style in ('DefiningClass', 'ParseKeywords') and convention == 'Positional':
        convention = 'Generic'
    if convention in ('Generic', 'Positional'):
        given = 'args'
        if convention == 'Positional' and kind in ('NEW', 'INIT'):
            given = 'argsFor%s(self, TYPE(%s), args, %s)' % (kind.title(), owner, str(not names and not varargs).lower())
        body += '    JSValue buffer[%d];\n    [[maybe_unused]] const JSValue* values = TRY_KEEPING(signature.bind(%s, buffer));\n' % (len(names) + 1, given)
    else:
        body += '    [[maybe_unused]] const JSValue* values = args.values;\n    UNUSED_VARIABLE(signature);\n'
    for (cpp_type, override), index in zip(parsed, order):
        if isinstance(index, str):
            arguments.append(index)
            continue
        plain = re.sub(r'^const |&$', '', cpp_type)
        default = defaults[index] and (override or default_value(plain, defaults[index]))
        if style == 'ParseKeywords' and not default:
            body += '    TRY_KEEPING(values[%d] || restoreError(buffer[%d]));\n' % (index, len(names))
        if plain == 'JSValue':
            arguments.append('values[%d] ? values[%d] : JSValue(%s)' % (index, index, default) if default and default != '{ }' else 'values[%d]' % index)
            continue
        inner = re.sub(r'^(?:Opt|std::optional)<(.*)>$', r'\1', plain)
        extra = ', "%s"' % INTEGERS[inner] if inner in INTEGERS else ', AcceptNone' if defaults[index] == 'None' and not override and (plain.endswith('*') or plain == 'CString') else ''
        declaration = '    %s p%d%s;\n' % (plain, index, ' { }' if default in ('', '{ }') else ' = ' + default)
        body = declaration + body if plain.endswith('Buffer') else body + declaration  # The first is released first.
        body += '    TRY_KEEPING(%sconvert(values[%d], p%d, { signature, %d }%s));\n' % ('!values[%d] || ' % index if default else '', index, index, index, extra)
        arguments.append('p%d' % index)
    if style == 'ParseKeywords':
        body += '    TRY_KEEPING(!buffer[%d] || restoreError(buffer[%d]));\n' % (len(names), len(names))
    return head + body + '    return %s(%s);\n}' % (function, ', '.join(arguments)), convention


modules, static_types, missing = [], [], []
for path in sys.argv[3:]:
    text = open(path).read()
    line_conditions = conditions(text)
    owners, definitions = {}, {}
    out = ['// Generated by generate_defs.py.']
    for m in MARKER.finditer(text):
        kind = m.group(1)
        pieces, end = group(text, m.end() - 1)
        condition = line_conditions[text.count('\n', 0, m.start())]
        owner = owners.setdefault(pieces[0], dict(functions=[], slots=[], getsets={}, members=[], foreign=[], constants=[], writes={}))
        if kind == 'PY_MACROS':
            out.append('static PyDict* %s(PyDict* dict)\n{\n    static const std::pair<const char*, int64_t> table[] = {\n%s\n        { } };\n    for (auto* entry = table; entry->first; ++entry)\n        dict->set(intern(entry->first), pyInt(entry->second));\n    return dict;\n}'
                       % (pieces[0], '\n'.join(guarded('defined(%s)' % n, '        { "%s", static_cast<int64_t>(%s) },' % (re.sub('^_(?=[SPC][CS]_)', '', re.sub('^(?=EV_|NOTE_|FILTER_)', 'KQ_', n.replace('EVFILT', 'FILTER'))), n)) for n in pieces[1:])))
        elif kind in ('PY_TYPE', 'PY_MODULE'):
            owner.update(kind=kind, name=eval(pieces[1]), rest=pieces[2:], condition=condition)
        elif kind == 'PY_STRUCT':
            owner.update(kind='PY_TYPE', name=eval(pieces[1]), rest=['PyStructSequence', 'tuple'], condition=condition, struct=pieces[2:])
            owner['members'] += [[name, 'length', 'ReadOnly', ' + %d' % (8 * i + 8)] for i, name in enumerate(pieces[2:]) if name != '_']
            owner['slots'].append(('tp_repr', 'structSequenceRepr', ''))
            owner['foreign'] += [('__reduce__', 'structSequenceReduce', 'DEF', 'NoArguments'), ('__replace__', 'structSequenceReplace', 'DEF', 'Generic')]
        elif kind in ('SLOT', 'USE_SLOT'):
            owner['slots'].append((pieces[1], pieces[2] if kind == 'USE_SLOT' else '_'.join(pieces[:2]), condition))
        elif kind in ('GETTER', 'SETTER'):
            owner['getsets'].setdefault(pieces[1], {'condition': condition})[kind] = ('unlessDeleted<%s, "%s">' if 'Given value' in group(text, end)[0] else '%s%.0s') % (
                'adapt%s<%s_%s_%s>' % (kind.title(), pieces[0], kind[:3].lower(), pieces[1]), pieces[1])
        elif kind == 'USE_GETSET':
            owner['getsets'][pieces[1]] = dict(condition=condition, GETTER=pieces[2], SETTER=pieces[3])
        elif kind == 'USE_METHOD':
            owner['foreign'].append(pieces[1:])
        elif kind == 'CONSTANT':
            owner['constants'].append('    dict->set(ID(%s), %s);' % tuple(pieces[1:]))
        elif kind == 'ONLY_WRITES':
            owner['writes'].update((name, pieces[1]) for name in pieces[2:])
        elif kind == 'MEMBER':
            owner['members'].append(pieces[1:])
        elif kind == 'ALIAS':
            owner['functions'].append((pieces[1],) + definitions[pieces[2], pieces[3]])
        elif kind == 'SHARE':
            for name in pieces[2:]:
                if (pieces[1], name) in definitions:
                    owner['functions'].append((name,) + definitions[pieces[1], name])
                elif name in owners[pieces[1]]['getsets']:
                    owner['getsets'][name] = owners[pieces[1]]['getsets'][name]
                else:
                    owner['members'] += [member for member in owners[pieces[1]]['members'] if member[0] == name]
                    owner['slots'] += [slot for slot in owners[pieces[1]]['slots'] if name in ('ALL_SLOTS', slot[0])]
        else:
            name = {'NEW': '__new__', 'INIT': '__init__', 'CALL': '__call__'}.get(kind) or pieces.pop(1)
            definitions[pieces[0], name] = (kind, pieces[0] + '_' + name, eval(pieces[1]) if len(pieces) > 1 else None, group(text, end)[0], condition)
            owner['functions'].append((name,) + definitions[pieces[0], name])

    for symbol, owner in owners.items():
        if 'kind' not in owner:
            continue  # Only a source for SHARE.
        is_module = owner['kind'] == 'PY_MODULE'
        known = docs.get(('module ' if is_module else '') + owner['name'], {'': [None, None, [0, 16, 0, 0, 0], []]})
        rank = {n: i for i, n in enumerate(known)}
        ordered = lambda items: sorted(items, key=lambda item: rank.get(item[0], len(rank)))
        doc_of = lambda n: known.get(n, [None, None])
        style_of = lambda n: (doc_of(n)[2 if n else 4:] or ['Usual:'])[0]
        code, methods = [], []
        defined = {f[0] for f in owner['functions'] + owner['foreign'] + owner['members'] + owner['slots']} | set(owner['getsets'])
        if not is_module:
            owner['slots'] += [(slot, function if name != '__new__' else 'structSequenceNew' if 'struct' in owner else 'exceptionNew' if known[''][2][0] & 1 << 30 else function, '') for name, slot, function in GENERIC_SLOTS if name in known[''][3] and not {name, slot} & defined]
            if '__class_getitem__' in known.keys() - defined:
                owner['foreign'].append(('__class_getitem__', 'genericAliasMethod', 'CLASSMETHOD', 'OneArgument'))
            if '__dict__' in known.keys() - defined:
                owner['getsets']['__dict__'] = dict(condition='', GETTER='genericGetDict', SETTER='genericSetDict')
        missing += ['%s.%s' % (owner['name'], n) for n in known.keys() - defined - {'', '__class_getitem__', '__dict__'}]
        for name, kind, function, signature, parameters, condition in owner['functions']:
            special = kind in ('NEW', 'INIT', 'CALL')
            text_, convention = wrapper('%s_%s_native' % (symbol, name), symbol, function, kind, owner['name'].rsplit('.')[-1] if special else name, signature or doc_of('' if special else name)[0], parameters, is_module,
                                        style_of(name if kind not in ('NEW', 'INIT') else '' if kind == 'INIT' or '__init__' not in known[''][3] else None))
            code.append(guarded(condition, text_))
            if special:
                owner['slots'].append(('tp_' + kind.lower(), '%s_%s_native' % (symbol, name), condition))
            else:
                methods.append((name, '%s_%s_native' % (symbol, name), kind, convention, condition))
        methods += [(name, function, kind, convention, '') for name, function, kind, convention in owner['foreign'] if name not in {m[0] for m in methods}]
        table = lambda kind, rows: code.append('static constexpr %s %s_%ss[] = {\n%s\n    { } };' % (kind, symbol, kind, '\n'.join(rows)))
        table('MethodDef', [guarded(c, '    { %s, %s, MethodDef::%s, MethodDef::%s, %s, %s, %s, MethodDef::%s, nativeID("%s.%s") },' % (quote(n), f, k.title(), v, quote(doc_of(n)[0]), quote(doc_of(n)[1]),
                                                                                                                            owner['writes'].get(n) or owner['writes'].get('ALL', 'Everything'), style_of(n).split(':')[0], owner['name'], n)) for n, f, k, v, c in ordered(methods)])
        if is_module:
            code.append('extern constexpr ModuleSpec %s_moduleSpec { %s, %s, %s_MethodDefs, %s_exec, &thisFile };' % (symbol, quote(owner['name']), quote(doc_of('')[1]), symbol, symbol))
            if '.' not in owner['name']:
                modules.append((symbol, owner['condition']))
        else:
            cpp, base = owner['rest'][:2]
            layout = known[''][2]
            if '_' in owner.get('struct', ()):
                layout[1] = 32 + 8 * owner['struct'][::-1].index('_')
            static_types += [guarded(owner['condition'], 'PY_STATIC_TYPE(%s)' % symbol) + '\n'] * (layout[0] >> 1 & 1)
            computed = {n: owner['getsets'].pop(n) for n in list(owner['getsets']) if style_of(n) == 'Member:'}
            table('MemberDef', [row for _, row in ordered([(n, guarded(g['condition'], '    { %s, MemberDef::Computed, ReadOnly, 0, %s, nullptr, %s },' % (quote(n), quote(doc_of(n)[1]), g['GETTER']))) for n, g in computed.items()] + [
                (r[0], '    { %s, memberKind<decltype(%s::%s)>, %s, __builtin_offsetof(%s, %s)%s, %s },' % (quote(r[0]), cpp, r[1], r[2] if len(r) > 2 else 'ReadOnly', cpp, r[1], ''.join(r[3:]), quote(doc_of(r[0])[1]))) for r in owner['members']])])
            table('GetSetDef', [guarded(g['condition'], '    { %s, %s, %s, %s },' % (quote(n), g.get('GETTER', 'nullptr'), g.get('SETTER', 'nullptr'), quote(doc_of(n)[1]))) for n, g in ordered(owner['getsets'].items())])
            code.append('static void %s_fillSlots([[maybe_unused]] Slots& slots)\n{\n%s\n}' % (symbol, '\n'.join(guarded(c, '    setSlot(slots.%s, %s);' % (s, f)) for s, f, c in owner['slots'])))
            code.append('static void %s_addConstants([[maybe_unused]] PyDict* dict)\n{\n%s\n}' % (symbol, '\n'.join(owner['constants'])))
            code.append('constinit TypeSpec %s_spec { %s, %s, %s, %s, layoutOf<%s>, %s_fillSlots, %s_addConstants, %s_MethodDefs, %s_MemberDefs, %s_GetSetDefs, %s, %d, %d, %d, %d, &thisFile };' % (
                symbol, quote(owner['name']), quote(known[''][0]), quote(known[''][1]), '&%s_spec' % base if symbol != base else 'nullptr', cpp, symbol, symbol, symbol, symbol, symbol,
                ' | '.join(['0x%xUL' % layout[0]] + owner['rest'][2:]), *layout[1:]))
        out.append(guarded(owner['condition'], '\n'.join(code)))
    out += ['EXPORT(%s, %s_)' % (name, name) for name in re.findall(r'^API\((\w+)\)', open(path).read(), re.M)]
    modules.append(None)
    outputs = [(os.path.basename(path)[:-4] + '.inc', '\n'.join(out) + '\n')]
    if path == sys.argv[-1]:
        outputs.append(('PyBuiltinModules.inc', '#ifdef PY_STATIC_TYPE\n%s#else\n%s#endif\n' % (''.join(static_types), ''.join(guarded(m[1], 'PY_BUILTIN_MODULE(%s)' % m[0]) + '\n' for m in modules if m))))
        outputs.append(('PyMissing.txt', '\n'.join(sorted(missing))))
    for name, content in outputs:
        target = os.path.join(out_dir, name)
        if not os.path.exists(target) or open(target).read() != content:
            open(target, 'w').write(content)

cells = [name for path in sys.argv[3:] for name in re.findall(r'PY_CELL\((\w+),', open(path).read())]
assert len(cells) == len(set(cells)), 'Cells share a name: %s' % {name for name in cells if cells.count(name) > 1}
