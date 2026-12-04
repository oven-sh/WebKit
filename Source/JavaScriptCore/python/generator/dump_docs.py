# Run with the reference interpreter, given its source directory: writes Docs.json, the signature and docstring of everything implemented natively.
import ctypes, glob, importlib, json, os, re, sys, sysconfig, types

sys.modules.update({'sys._jit': sys._jit, 'sys.monitoring': sys.monitoring})
names = ['sys._jit', 'sys.monitoring'] + list(sys.builtin_module_names) + sorted(f.split('.')[0] for f in os.listdir(sysconfig.get_config_var('DESTSHARED')) if f.endswith('.so'))
docs = {}


def complaint(function):
    """What it calls itself when there are too many arguments, and the next word."""
    reader, writer = os.pipe()
    if not os.fork():
        try:
            function(*[None] * 40)
        except TypeError as error:
            os.write(writer, str(error).encode())
        finally:
            os._exit(0)
    os.close(writer)
    os.wait()
    with open(reader) as file:
        return re.match(r'([\w.]+)(?:\(\))? (takes|expected) ', file.read())


def style(value):
    """How the arguments are parsed, unless the signature tells."""
    if isinstance(value, type):
        return [f'{"Unpack" if m[2] == "takes" else "Usual"}:{m[1]}'] if (m := complaint(value)) else []
    if isinstance(value, types.MemberDescriptorType):
        return ['Member:']
    if not isinstance(value, (types.BuiltinFunctionType, types.MethodDescriptorType, types.ClassMethodDescriptorType)):
        return []
    definition = ctypes.c_void_p.from_address(id(value) + (16 if isinstance(value, types.BuiltinFunctionType) else 40))
    flags = ctypes.c_int.from_address(definition.value + 16).value
    if flags & 0x200 or not flags & 1:
        return ['DefiningClass:'] * (flags >> 9)
    ctypes.pythonapi.PyCFunction_New.restype = ctypes.py_object
    m = complaint(ctypes.pythonapi.PyCFunction_New(definition, ctypes.py_object(getattr(value, '__self__', None))))
    return [f'{"ParseKeywords" if flags & 2 else "ParseTuple" if m and m[2] == "takes" else "UnpackTuple"}:{m[1] if m else ""}']


def entry(value):
    doc = getattr(value, '__doc__', None)
    return [getattr(value, '__text_signature__', None), doc if isinstance(doc, str) else None, *style(value)]


for name in names:
    if name.startswith(('xx', '_xx', '_testlimited', '_testclinic', '_ctypes_test', '_testcapi', '_testinternalcapi', '_testmulti', '_testsingle', '_testimport', '_testexternal')):
        continue
    try:
        module = importlib.import_module(name)
    except ImportError:
        continue
    docs['module ' + name] = {'': [None, module.__doc__], **{k: entry(v) for k, v in vars(module).items() if isinstance(v, types.BuiltinFunctionType)}}

native = (types.MethodDescriptorType, types.ClassMethodDescriptorType, types.GetSetDescriptorType, types.MemberDescriptorType, staticmethod)
pending, seen = [object], set()
while pending:
    cls = pending.pop()
    if cls in seen:
        continue
    seen.add(cls)
    pending.extend(type.__subclasses__(cls))
    if '__firstlineno__' in vars(cls) or cls.__name__.startswith('LP_') or (cls.__name__ != 'AST' and getattr(cls, '__module__', '_test').startswith(('_test', 'ast'))):
        continue
    members = {k: entry(getattr(v, '__func__', v)) for k, v in vars(cls).items() if isinstance(v, native) and k != '__new__'}
    name = cls.__name__ if cls.__module__ == 'builtins' else cls.__module__ + '.' + cls.__name__
    special = [k for k, v in vars(cls).items() if isinstance(v, types.WrapperDescriptorType) or k == '__new__']
    layout = [cls.__flags__ & ~(1 << 19), cls.__basicsize__, cls.__itemsize__, cls.__dictoffset__, cls.__weakrefoffset__]
    docs[name] = {'': [type.__dict__['__text_signature__'].__get__(cls), type.__dict__['__doc__'].__get__(cls) if isinstance(type.__dict__['__doc__'].__get__(cls), str) else None, layout, special, *style(cls)], **members}

# What other platforms have.
for name, size, special in [('select.kevent', 48, '__new__ __init__ __repr__ __lt__'), ('select.kqueue', 24, '__new__ __del__ __getattribute__')]:
    docs[name] = {'': [None, '', [0x1200, size, 0, 0, 0], special.split()]}
for path in sorted(glob.glob(sys.argv[1] + '/Modules/*.c') + glob.glob(sys.argv[1] + '/Modules/_[im]*/*.c') + glob.glob(sys.argv[1] + '/P[Cy]*/*.c')):
    text = open(path).read()
    generated = os.path.join(os.path.dirname(path), 'clinic', os.path.basename(path) + '.h')
    strings = {k: eval(f'({v})') for k, v in re.findall(r'PyDoc_STRVAR\((\w+),\n(".*?")\);\n', open(generated).read(), re.S)} if os.path.exists(generated) else {}
    for owner, name, symbol in re.findall(r'\[clinic input\]\n(?:@.*\n)*([\w.]+)\.(\w+)(?: as (\w+))?', text):
        doc = strings.get((symbol or f'{owner}.{name}'.removesuffix('.__new__').replace('.', '_')) + '__doc__', '')
        owner = {'os': 'posix', 'signal': '_signal'}.get(owner, owner)
        members = docs.get(owner if '.' in owner else 'module ' + owner)
        if members and (m := re.match(r'\w+(\(.*?\))\n--\n\n(.*)', doc, re.S)):
            if name == '__new__':
                members[''][:2] = m.groups() if members[''][1] == '' else members[''][:2]
            elif name != '__init__':
                members.setdefault(name, [re.sub(r'\n +', ' ', m[1]), m[2] or None])
    for name, doc in re.findall(r'\{"(st_\w+)", +"(.*)"\}', text):
        docs['os.stat_result'].setdefault(name, [None, doc, 'Member:'])
    for doc in re.findall(r'kqueue_event_doc,\n(".*?")\);', text, re.S):
        docs['select.kevent'][''][1], docs['select.kqueue']['closed'] = eval(doc), [None, 'True if the kqueue handler is closed']

with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'Docs.json'), 'w') as f:
    f.write('{\n' + ',\n'.join('%s: {\n%s\n}' % (json.dumps(k), ',\n'.join(' %s: %s' % (json.dumps(n), json.dumps(e)) for n, e in v.items())) for k, v in sorted(docs.items())) + '\n}\n')
