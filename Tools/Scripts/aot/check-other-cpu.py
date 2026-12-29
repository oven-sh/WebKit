#!/usr/bin/env python3
"""Finds what Source/JavaScriptCore/othercpu defines differently from the rest of the program under the same name.

    check-other-cpu.py <build directory> [--define NAME[=VALUE]].. [--jobs N] [--only <regular expression>] [--keep <folder>] [--list-calls]

The sources that othercpu/ includes are compiled twice, once for each processor. An inline function, a member of a template or a member that is defined in its class is a weak symbol:
of two with the same name the linker keeps either one and says nothing. Which ones are left to the linker depends on what the C++ compiler inlines, so a build that works proves
nothing about the next. This compiles every C++ source of the build without inlining anything and compares the two definitions, byte by byte and relocation by relocation.

What it prints needs another name on the other processor: an anonymous namespace, or a line in assembler/TargetCPUBegin.h and assembler/TargetCPUEnd.h.

--list-calls prints instead what othercpu/ uses and another source defines. None of it may depend on the processor we run on.

The build directory must be for ELF and have been built once, so that the generated headers exist. Run it for x64 and for ARM64. Exits with 1 if it finds anything.
"""
import argparse, collections, concurrent.futures, hashlib, json, os, re, shlex, shutil, struct, subprocess, sys, tempfile

FLAGS_WITH_A_VALUE = {"-o", "-c", "-MF", "-MT", "-MQ", "-mllvm"}
FLAGS_TO_DROP = re.compile(r"^(-MD|-MMD|-O[0-3sz]|-g\S*|-W\S+|-mllvm=\S+|-fpch-\S+|-fdiagnostics-color\S*|-flto\S*|-fwhole-program-vtables|-fsanitize\S*|-fprofile\S*|-fdebug-\S+|-Xclang)$")
# Position-independent code takes another way to what its own source defines.
FLAGS_TO_ADD = ["-O0", "-g0", "-w", "-fno-pic", "-fno-pie", "-ffunction-sections", "-fdata-sections", "-DRELEASE_WITHOUT_OPTIMIZATIONS", "-DALWAYS_INLINE=inline", "-DALWAYS_INLINE_LAMBDA=", "-D__COUNTER__=0", "-U_GLIBCXX_ASSERTIONS"]
SHT_SYMTAB, SHT_RELA, SHT_NOBITS = 2, 4, 8
SHF_MERGE, SHF_STRINGS = 0x10, 0x20
STB_LOCAL, STB_WEAK = 0, 2
STT_SECTION = 3
SHN_LORESERVE, SHN_XINDEX, SHT_SYMTAB_SHNDX = 0xFF00, 0xFFFF, 18
EM_X86_64, R_X86_64_PC32 = 62, 2

Section = collections.namedtuple("Section", "kind flags offset size link info entry_size")
Symbol = collections.namedtuple("Symbol", "name binding kind section value")


class ObjectFile:
    def __init__(self, path):
        with open(path, "rb") as file:
            self.data = data = file.read()
        if data[:6] != b"\x7fELF\x02\x01":
            sys.exit("%s is not a 64-bit little-endian ELF object" % path)
        self.machine = struct.unpack_from("<H", data, 18)[0]
        table, count = struct.unpack_from("<Q", data, 40)[0], struct.unpack_from("<H", data, 60)[0]
        count = count or struct.unpack_from("<Q", data, table + 32)[0]
        self.sections = [Section(kind, flags, offset, size, link, info, entry_size) for _, kind, flags, _, offset, size, link, info, _, entry_size in struct.iter_unpack("<IIQQQQIIQQ", data[table : table + 64 * count])]  # fmt: skip
        symbols = next(section for section in self.sections if section.kind == SHT_SYMTAB)
        names = self.sections[symbols.link].offset
        extended = next((section.offset for section in self.sections if section.kind == SHT_SYMTAB_SHNDX), None)
        self.symbols = []
        for index, (name, info, _, section, value, _) in enumerate(struct.iter_unpack("<IBBHQQ", self.bytes_of(symbols))):
            if section == SHN_XINDEX:
                section = struct.unpack_from("<I", data, extended + 4 * index)[0]
            elif section >= SHN_LORESERVE:
                section = None
            self.symbols.append(Symbol(data[names + name : data.index(b"\0", names + name)], info >> 4, info & 15, section, value))
        self.relocations = {section.info: section for section in self.sections if section.kind == SHT_RELA}
        self.digests = {}

    def bytes_of(self, section):
        return bytes(section.size) if section.kind == SHT_NOBITS else self.data[section.offset : section.offset + section.size]

    def target_of(self, symbol, kind, addend, open_sections):
        if symbol.binding != STB_LOCAL or not symbol.section:
            return (symbol.name, addend)
        section = self.sections[symbol.section]
        if section.flags & SHF_MERGE:
            start = section.offset + symbol.value
            if symbol.kind == STT_SECTION:
                start += addend + (4 if self.machine == EM_X86_64 and kind == R_X86_64_PC32 else 0)
                addend = 0
            end = self.data.index(b"\0" * section.entry_size, start) if section.flags & SHF_STRINGS else start + section.entry_size
            return (self.data[start:end], addend)
        if symbol.section in open_sections:
            return (len(open_sections) - open_sections.index(symbol.section), symbol.value + addend)
        return (self.digest_of(symbol.section, open_sections), symbol.value + addend)

    def digest_of(self, index, open_sections=()):
        if index not in self.digests or open_sections:
            digest = hashlib.sha1(self.bytes_of(self.sections[index]))
            if index in self.relocations:
                for offset, info, addend in struct.iter_unpack("<QQq", self.bytes_of(self.relocations[index])):
                    target = self.target_of(self.symbols[info >> 32], info & 0xFFFFFFFF, addend, open_sections + (index,))
                    digest.update(repr((offset, info & 0xFFFFFFFF, target)).encode())
            if open_sections:
                return digest.digest()
            self.digests[index] = digest.digest()
        return self.digests[index]


def flags_and_prefix_of(entry, defines):
    arguments = shlex.split(entry["command"]) if "command" in entry else list(entry["arguments"])
    kept, prefix, rest = [], [], iter(arguments)
    for argument in rest:
        if argument in FLAGS_WITH_A_VALUE:
            next(rest)
        elif argument in ("-include", "-include-pch"):
            header = next(rest)
            header = re.sub(r"\.pch$", "", next(rest) if header == "-Xclang" else header)
            if header not in prefix:
                prefix.append(header)
        elif not FLAGS_TO_DROP.match(argument):
            kept.append(argument)
    return tuple(kept + FLAGS_TO_ADD + ["-D" + define for define in defines]), tuple(prefix)


def precompiled_prefix(directory, flags, prefix, folder):
    return os.path.join(folder, hashlib.sha1(repr((directory, flags, prefix)).encode()).hexdigest()[:8] + ".pch")


def precompile(directory, flags, prefix, folder):
    output = precompiled_prefix(directory, flags, prefix, folder)
    with open(output + ".h", "w") as file:
        file.writelines('#include "%s"\n' % os.path.join(directory, header) for header in prefix)
    result = subprocess.run([*flags, "-x", "c++-header", output + ".h", "-o", output], cwd=directory, capture_output=True, text=True)
    return result.stderr if result.returncode else None


def read(entry, folder, options, names):
    flags, prefix = flags_and_prefix_of(entry, options.define)
    output = os.path.join(folder, hashlib.sha1(repr((entry["directory"], entry["output"], flags)).encode()).hexdigest()[:8] + "-" + os.path.basename(entry["file"]) + ".o")
    include = ["-include-pch", precompiled_prefix(entry["directory"], flags, prefix, folder)] if prefix else []
    result = subprocess.run([*flags, *include, "-c", entry["file"], "-o", output], cwd=entry["directory"], capture_output=True, text=True)
    if result.returncode:
        return entry["file"], result.stderr, None
    file = ObjectFile(output)
    if not options.keep:
        os.remove(output)
    wanted = [symbol for symbol in file.symbols if symbol.binding != STB_LOCAL and (names is None or symbol.name in names)]
    weak = {symbol.name: file.digest_of(symbol.section) for symbol in wanted if symbol.section and symbol.binding == STB_WEAK}
    return entry["file"], None, (weak, {symbol.name for symbol in wanted if symbol.section}, {symbol.name for symbol in wanted if symbol.section == 0})


def read_all(entries, folder, options, names):
    with concurrent.futures.ProcessPoolExecutor(options.jobs) as pool:
        prefixes = {(entry["directory"], *flags_and_prefix_of(entry, options.define)) for entry in entries}
        for errors in [pool.submit(precompile, *prefix, folder) for prefix in prefixes if prefix[2]]:
            if errors.result() is not None:
                sys.exit("A prefix does not compile:\n%s" % errors.result()[:4000])
        for source, errors, result in pool.map(read, entries, [folder] * len(entries), [options] * len(entries), [names] * len(entries)):
            if errors is not None:
                sys.exit("%s does not compile:\n%s" % (source, errors[:4000]))
            yield (source,) + result


def demangled(names):
    tool = shutil.which("llvm-cxxfilt") or shutil.which("c++filt")
    if not tool:
        return [name.decode() for name in names]
    return subprocess.run([tool], input=b"\n".join(names), capture_output=True, check=True).stdout.decode().splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build")
    parser.add_argument("--define", action="append", default=[])
    parser.add_argument("--jobs", type=int, default=os.cpu_count())
    parser.add_argument("--only", default="", help="which sources to compare othercpu/ with")
    parser.add_argument("--keep", help="where to leave the objects, to disassemble what differs")
    parser.add_argument("--list-calls", action="store_true")
    options = parser.parse_args()

    with open(os.path.join(options.build, "compile_commands.json")) as file:
        entries = [entry for entry in json.load(file) if entry["file"].endswith(".cpp") and os.path.isfile(os.path.join(entry["directory"], entry.get("output", "")))]
    for_other_cpu = [entry for entry in entries if "/JavaScriptCore/othercpu/" in entry["file"]]
    if not for_other_cpu:
        sys.exit("No command of %s compiles a source of othercpu/: build it first" % options.build)
    others = [entry for entry in entries if entry not in for_other_cpu and re.search(options.only, entry["file"])]

    with tempfile.TemporaryDirectory() as temporary:
        folder = os.path.abspath(options.keep or temporary)
        os.makedirs(folder, exist_ok=True)
        definitions, definitions_elsewhere, defined, used = collections.defaultdict(dict), collections.defaultdict(dict), set(), set()
        for source, weak, defined_there, used_there in read_all(for_other_cpu, folder, options, None):
            for name, digest in weak.items():
                definitions[name].setdefault(digest, source)
            defined |= defined_there
            used |= used_there
        used -= defined
        source_of_used = {}
        for source, weak, defined_there, _ in read_all(others, folder, options, frozenset(definitions) | used):
            for name, digest in weak.items():
                definitions_elsewhere[name].setdefault(digest, source)
            for name in defined_there & used:
                source_of_used.setdefault(name, source)

    if options.list_calls:
        names = sorted(source_of_used, key=lambda name: (source_of_used[name], name))
        for name, readable in zip(names, demangled(names)):
            print("%s: %s" % (os.path.basename(source_of_used[name]), readable))
        return 0
    # The other sources have other flags than one another, so a definition is as it should be if any of them has it.
    differing = sorted(name for name, sources in definitions.items() if name in definitions_elsewhere and not sources.keys() <= definitions_elsewhere[name].keys())
    for name, readable in zip(differing, demangled(differing)):
        sources = list(definitions[name].values()) + list(definitions_elsewhere[name].values())
        print("%s\n    %s: %s" % (readable, name.decode(), ", ".join(map(os.path.basename, sources))))
    print("%d of %d weak definitions differ, in %d sources" % (len(differing), len(definitions), len(for_other_cpu) + len(others)))
    return 1 if differing else 0


if __name__ == "__main__":
    sys.exit(main())
