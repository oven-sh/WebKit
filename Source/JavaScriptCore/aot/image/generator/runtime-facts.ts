import { existsSync, mkdirSync, readdirSync, readFileSync, writeFileSync } from "node:fs";
import { basename, join, relative, resolve, sep } from "node:path";
import { parseArgs } from "node:util";

const compilerDirectories = [
  "builtins",
  "codegen",
  "driver",
  "facts",
  "image",
  "machine",
  "object",
  "plan",
  "stubs",
  "walk",
];
// How many lines of a source are rightly about the process that runs them. No limit for what only the run time has.
const linesAboutThisProcess = new Map([
  ["builtins/AOTBuiltinArrayOperations.cpp", Infinity],
  ["builtins/AOTBuiltinTable.cpp", 1],
  ["builtins/AOTBuiltinTable.h", 6],
  ["builtins/AOTBuiltinTableValidation.cpp", 1],
  ["builtins/AOTIntlBuiltinOperations.cpp", Infinity],
  ["image/AOTCodeSites.h", 4],
  ["image/AOTFaultTable.cpp", 20],
  ["image/AOTImage.cpp", 1],
  ["image/AOTImageLoading.cpp", Infinity],
  ["image/AOTImageLoading.h", Infinity],
  ["image/AOTImageText.cpp", Infinity],
  ["image/AOTLoadedObject.h", Infinity],
  ["image/AOTRegExpInProcessLoader.cpp", Infinity],
  ["ir/AOTEffects.h", 1],
  ["machine/AOTMachine.h", 3],
  ["machine/AOTMachineFrameChecker.cpp", 2],
  ["object/AOTCellFormat.cpp", 1],
  ["object/AOTCellFormat.h", 1],
  ["object/AOTClosureWord.h", 8],
  ["runtime/AOTBigIntArithmetic.h", 1],
  ["runtime/AOTEmptyPages.h", 1],
  ["runtime/AOTInstanceLayout.h", 3],
  ["runtime/AOTOperationScope.h", 1],
  ["runtime/AOTRemovableFeature.h", Infinity],
  ["runtime/AOTState.h", 3],
  ["stubs/AOTStubLeafConvention.h", 3],
  ["support/AOTTarget.h", 5],
  ["walk/AOTWalkStringFoldsByEngine.cpp", 1],
]);
const testOfBuildMachine = new RegExp(
  [
    String.raw`\b(?:OS|PLATFORM)\(\w+\)`,
    String.raw`\b(?:TARGET_)?CPU\((?:X86|ARM)\w*\)`,
    String.raw`\b(?:__APPLE__|__aarch64__|__linux__|__x86_64__|_WIN32|_WIN64|AOT_LEAVES_PRESERVE_MOST|AOT_LOOP_POLLS_FAULT)\b`,
    String.raw`\b(?:hostArchitecture|isDarwin|isIOS|isLinuxOrFreeBSD|isWindows|targetOfThisBuild)\(\)`,
    String.raw`\b(?:CPUFeatureSet::(?:buildTarget|host)|Reg::(?:first|last|maxIndex))\(\)`,
    String.raw`\bRegisterSet::(?!fromIterable\b)\w+\(`,
  ].join("|"),
  "g",
);
const runtimeHeadersWithNamedOffsets = ["runtime/AOTAsyncAwaitConditions.h"];
const instanceLayoutHeader = "runtime/AOTInstanceLayout.h";
const layoutToldByRuntimeHeader = "jit/RuntimeLayout.h";
const namespaceOfFolder = new Map([
  ["aot", "AOT"],
  ["b3", "B3"],
  ["ffi", "FFI"],
  ["jit", "AOT"],
  ["wasm", "Wasm"],
  ["yarr", "Yarr"],
]);
const factsFile = "AOTRuntimeFactsOfLayouts.def";
const includesFile = "AOTRuntimeFactsOfLayoutsIncludes.h";
const leftOutFile = "aot/image/AOTRuntimeFactsLeftOut.txt";

const className = String.raw`((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*(?:<[\w:, ]+>)?(?:::[A-Za-z_]\w*)*)`;
const patterns: {
  pattern: RegExp;
  expression: (match: RegExpMatchArray) => string;
  owner: (match: RegExpMatchArray) => string;
}[] = [
  {
    pattern: new RegExp(String.raw`\b${className}::(offsetOf\w*|\w+Offset)\(\)`, "g"),
    expression: match => `${match[1]}::${match[2]}()`,
    owner: match => match[1]!,
  },
  {
    pattern: /\bOBJECT_OFFSETOF\(\s*([^(),]+?)\s*,\s*([\w.[\]]+)\s*\)/g,
    expression: match => `OBJECT_OFFSETOF(${match[1]}, ${match[2]})`,
    owner: match => match[1]!,
  },
  {
    pattern: /\b(AOT_INSTANCE_(?:PREFIX_)?OFFSET)\(\s*([\w.[\]]+)\s*\)/g,
    expression: match => `${match[1]}(${match[2]})`,
    owner: () => "Instance",
  },
  {
    pattern: /\b(MarkedBlock|MarkedSpace|PreciseAllocation)::([a-z]\w*)\b(?!\s*[(<])/g,
    expression: match => `${match[1]}::${match[2]}`,
    owner: match => match[1]!,
  },
  {
    pattern: /\b(Instance|MutatorMarkStackLayout)::(offsetOf\w*|segmentCapacity)\b(?!\s*[(<])/g,
    expression: match => `${match[1]}::${match[2]}`,
    owner: match => match[1]!,
  },
];

const commentOrLiteral = /\/\/.*|"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)'/g;
const anyCommentOrLiteral = /\/\*[^]*?\*\/|\/\/.*|"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)'/g;
const withoutComment = (line: string): string =>
  line.replace(commentOrLiteral, found => (found.startsWith("//") ? "" : found));

function byCodeUnit(left: string, right: string): number {
  return left < right ? -1 : left > right ? 1 : 0;
}

function filesUnder(directory: string, isWanted: (path: string) => boolean): string[] {
  const found: string[] = [];
  const pending = [directory];
  for (const current of pending) {
    for (const entry of readdirSync(current, { withFileTypes: true })) {
      const path = join(current, entry.name);
      if (entry.isDirectory()) pending.push(path);
      else if (isWanted(path)) found.push(path);
    }
  }
  return found.sort(byCodeUnit);
}

function isCompilerSource(path: string): boolean {
  const name = basename(path);
  return (
    /\.(cpp|h)$/.test(name) &&
    !name.startsWith("AOTRuntimeFact") &&
    !name.startsWith("AOTRuntimeDescription") &&
    !path.replaceAll("\\", "/").includes("/generated/")
  );
}

interface RuntimeFacts {
  facts: string;
  includes: string;
}

interface ConditionalFrame {
  earlierArms: string[];
  arm: string | null;
}

const allOf = (conditions: string[]): string =>
  conditions.length === 1 ? conditions[0]! : conditions.map(condition => `(${condition})`).join(" && ");
const conditionOf = (frame: ConditionalFrame): string =>
  allOf([...frame.earlierArms.map(arm => `!(${arm})`), ...(frame.arm === null ? [] : [frame.arm])]);

function forEachLineWithGuard(text: string, visit: (line: string, guard: string) => void): void {
  const frames: ConditionalFrame[] = [];
  for (const line of text.split("\n")) {
    const directive = /^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b\s*(.*?)\s*(?:\/\/.*)?$/.exec(line);
    if (!directive) {
      // Every platform lists the same facts, so that one can be compared with another.
      const conditions = frames
        .map(conditionOf)
        .filter(condition => condition !== "ENABLE(AOT)" && !/\b(?:TARGET_CPU|CPU|OS)\(|\bJSC_COMPILES_FOR_THIS_CPU\b/.test(condition));
      visit(line, conditions.length ? allOf(conditions) : "");
      continue;
    }
    const [, kind, rest] = directive;
    const top = frames.at(-1);
    if (kind === "if") frames.push({ earlierArms: [], arm: rest! });
    else if (kind === "ifdef") frames.push({ earlierArms: [], arm: `defined(${rest})` });
    else if (kind === "ifndef") frames.push({ earlierArms: [], arm: `!defined(${rest})` });
    else if (kind === "endif") frames.pop();
    else if (top) {
      if (top.arm !== null) top.earlierArms.push(top.arm);
      top.arm = kind === "elif" ? rest! : null;
    }
  }
}

function findTestsOfBuildMachine(aot: string): string[] {
  const errors: string[] = [];
  const sources = [
    ...[...compilerDirectories, "ir"].flatMap(directory => filesUnder(join(aot, directory), isCompilerSource)),
    ...["runtime", "support"].flatMap(directory => filesUnder(join(aot, directory), path => path.endsWith(".h"))),
  ];
  for (const file of sources) {
    const text = readFileSync(file, "utf8");
    const code = text.replace(anyCommentOrLiteral, found => found.replace(/./g, "")).split("\n");
    const hasPartCompiledTwice = text.includes('#include "TargetCPUBegin.h"');
    let isCompiledTwice = false;
    const found = text.split("\n").flatMap((line, index) => {
      const included = /^#include "TargetCPU(Begin|End)\.h"/.exec(line);
      if (included) isCompiledTwice = included[1] === "Begin";
      const test = code[index]!.match(testOfBuildMachine)?.find(
        name => !(isCompiledTwice && name.startsWith("CPU(")) && !(hasPartCompiledTwice && name.startsWith("TARGET_CPU(")),
      );
      return test ? [`${file}:${index + 1}: ${test} is about the machine that builds. Ask isARM64(), isX86_64(), targetRuntime() or TargetRegisters.`] : [];
    });
    const expected = linesAboutThisProcess.get(relative(aot, file).replaceAll(sep, "/")) ?? 0;
    if (found.length === expected || expected === Infinity) continue;
    errors.push(...found, `${file}: linesAboutThisProcess of runtime-facts.ts expects ${expected} such lines, not ${found.length}.`);
  }
  return errors;
}

function collectRuntimeFacts(javaScriptCore: string, generatorsSharedWithJITs: string[]): RuntimeFacts {
  const leftOutPath = join(javaScriptCore, leftOutFile);
  const leftOut = new Set(
    (existsSync(leftOutPath) ? readFileSync(leftOutPath, "utf8") : "")
      .split("\n")
      .filter(line => line && !line.startsWith("#"))
      .map(line => line.split(" | ")[0]!),
  );
  const told = new Map<string, string>();
  for (const [, name, value] of readFileSync(join(javaScriptCore, layoutToldByRuntimeHeader), "utf8").matchAll(
    /^    macro\(\w+, (\w+), (.*)\)(?: \\)?$/gm,
  )) {
    for (const { pattern, expression } of patterns) {
      const [match] = value!.matchAll(pattern);
      if (match?.[0] === value!.replace(/^Wasm::/, "") || match?.[0] === value) told.set(expression(match).replace(/^Wasm::/, ""), name!);
    }
  }
  const errors = new Set(findTestsOfBuildMachine(join(javaScriptCore, "aot")));
  const owners = new Map<string, string>();
  const namespaces = new Map<string, string>();
  const guards = new Map<string, Set<string>>();
  const sources = [
    ...compilerDirectories.flatMap(directory => filesUnder(join(javaScriptCore, "aot", directory), isCompilerSource)),
    ...runtimeHeadersWithNamedOffsets.map(header => join(javaScriptCore, "aot", header)),
    ...generatorsSharedWithJITs,
  ];
  for (const file of sources) {
    forEachLineWithGuard(readFileSync(file, "utf8"), (line, guard) => {
      const code = withoutComment(line);
      for (const { pattern, expression, owner } of patterns) {
        for (const match of code.matchAll(pattern)) {
          const text = expression(match);
          if (leftOut.has(`${basename(file)}: ${text}`) || leftOut.has(text)) continue;
          const member = told.get(text.replace(/^Wasm::/, ""));
          if (member) {
            if (!/^\s*static_assert\(/.test(code))
              errors.add(`${file}: ${text} is not the same on every platform. Read RuntimeLayout::${member}.`);
            continue;
          }
          const namespace = namespaceOfFolder.get(relative(javaScriptCore, file).split(sep)[0]!)!;
          if (!namespaces.has(text) || namespace === "AOT") namespaces.set(text, namespace);
          owners.set(text, owner(match));
          if (!guards.has(text)) guards.set(text, new Set());
          guards.get(text)!.add(guard);
        }
      }
    });
  }
  if (errors.size) throw new Error([...errors].join("\n"));
  forEachLineWithGuard(readFileSync(join(javaScriptCore, "aot", instanceLayoutHeader), "utf8"), (line, guard) => {
    const constant = /^    static constexpr \w+ (\w+) = /.exec(line);
    if (!constant) return;
    const text = `InstanceLayout::${constant[1]}`;
    owners.set(text, "InstanceLayout");
    namespaces.set(text, "AOT");
    if (!guards.has(text)) guards.set(text, new Set());
    guards.get(text)!.add(guard);
  });
  const headers = new Set(filesUnder(javaScriptCore, path => path.endsWith(".h")).map(path => basename(path)));
  const headersDeclaring = new Map<string, string[]>();
  for (const path of filesUnder(join(javaScriptCore, "aot"), path => path.endsWith(".h") && isCompilerSource(path))) {
    if (path.replaceAll("\\", "/").includes("/tests/")) continue;
    for (const [, name] of readFileSync(path, "utf8").matchAll(/^(?:struct|class) (?:[A-Z_]+ )?(\w+)\b[^;]*$/gm)) {
      headersDeclaring.set(name!, [...(headersDeclaring.get(name!) ?? []), basename(path)]);
    }
  }
  const includes = new Set<string>();
  for (const [text, owner] of owners) {
    const namespace = namespaces.get(text)!;
    for (const part of owner.replace(/<.*/, "").split("::")) {
      const named = [`${part}.h`, `${namespace}${part}.h`, `Yarr${part}.h`].filter(header => headers.has(header));
      const declaring = named.length || namespace !== "AOT" ? [] : (headersDeclaring.get(part) ?? []);
      if (declaring.length > 1) throw new Error(`${part} is declared in ${declaring.join(" and in ")}`);
      for (const header of [...named, ...declaring]) includes.add(header);
    }
  }
  const byGuard = new Map<string, { facts: string; constants: string }>();
  let numberOfConstants = 0;
  for (const text of [...owners.keys()].sort(byCodeUnit)) {
    const seen = guards.get(text)!;
    const guard = seen.has("")
      ? ""
      : [...seen]
          .sort(byCodeUnit)
          .map(one => (seen.size > 1 ? `(${one})` : one))
          .join(" || ");
    if (!byGuard.has(guard)) byGuard.set(guard, { facts: "", constants: "" });
    const block = byGuard.get(guard)!;
    const namespace = namespaces.get(text)!;
    let value = text;
    if (namespace !== "AOT") {
      const constant = `runtimeFact${numberOfConstants++}`;
      block.constants += `namespace JSC::${namespace} { static constexpr auto ${constant} = ${text}; }\n`;
      value = `${namespace}::${constant}`;
    }
    block.facts += `AOT_RUNTIME_FACT("${text}", asWord(${value}))\n`;
  }
  const head = "// Generated by aot/image/generator/runtime-facts.ts from the sources of the compiler. Do not edit.\n";
  const blocks = (part: "facts" | "constants"): string =>
    [...byGuard.keys()]
      .sort(byCodeUnit)
      .map(guard => {
        const lines = byGuard.get(guard)![part];
        return guard && lines ? `#if ${guard}\n${lines}#endif\n` : lines;
      })
      .join("");
  return {
    facts: head + blocks("facts"),
    includes:
      head +
      [...includes]
        .sort(byCodeUnit)
        .map(header => `#include "${header}"\n`)
        .join("") +
      blocks("constants"),
  };
}

function writeIfChanged(path: string, text: string): void {
  if (existsSync(path) && readFileSync(path, "utf8") === text) return;
  writeFileSync(path, text);
}

const { values, positionals } = parseArgs({
  strict: true,
  allowPositionals: true,
  options: { "javascriptcore": { type: "string" }, "out": { type: "string" } },
});
if (values.javascriptcore === undefined || values.out === undefined || positionals.length === 0) {
  console.error(
    "usage: <bun or node> aot/image/generator/runtime-facts.ts --javascriptcore <Source/JavaScriptCore> --out <dir> <generator shared with the JITs>..",
  );
  process.exit(1);
}
const { facts, includes } = collectRuntimeFacts(resolve(values.javascriptcore), positionals);
mkdirSync(values.out, { recursive: true });
writeIfChanged(join(values.out, factsFile), facts);
writeIfChanged(join(values.out, includesFile), includes);
