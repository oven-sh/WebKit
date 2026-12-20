// bun Tools/Scripts/check-yarr-canonicalize-ucs2.ts [--write]
//
// Source/JavaScriptCore/yarr/YarrCanonicalizeUCS2.cpp is checked in, and it is what YarrCanonicalizeUCS2.js writes from
// Source/JavaScriptCore/ucd. Fails when the two differ, which is what an update of ucd/ alone leaves behind: the tables
// of /iu and of \p{...} are made from ucd/ by the build, and this one is not. --write: writes the file.
// The build of JavaScriptCore runs this (CMakeLists.txt). The generator reads ucd/ and nothing of the engine that runs it.

import { readFileSync, writeFileSync } from "node:fs";
import { resolve } from "node:path";
import { runInNewContext } from "node:vm";

const yarr = resolve(import.meta.dirname, "../../Source/JavaScriptCore/yarr");
const generator = resolve(yarr, "YarrCanonicalizeUCS2.js");
const table = resolve(yarr, "YarrCanonicalizeUCS2.cpp");

// What the generator has of the jsc shell. It is a script, not a module: it assigns to names that it does not declare.
const lines: string[] = [];
runInNewContext(
  readFileSync(generator, "utf8"),
  { readFile: (path: string) => readFileSync(resolve(yarr, path), "utf8"), print: (...values: unknown[]) => lines.push(values.join(" ")) },
  { filename: generator },
);
const generated = lines.join("\n") + "\n";

if (process.argv.includes("--write")) {
  writeFileSync(table, generated);
  console.log(`wrote ${table}`);
} else if (readFileSync(table, "utf8") !== generated) {
  const committed = readFileSync(table, "utf8").split("\n");
  const first = generated.split("\n").findIndex((line, index) => line !== committed[index]);
  console.error(`${table}:${first + 1} is not what YarrCanonicalizeUCS2.js writes from ../ucd:`);
  console.error(`  has:     ${committed[first] ?? ""}`);
  console.error(`  written: ${generated.split("\n")[first] ?? ""}`);
  console.error("Run: bun Tools/Scripts/check-yarr-canonicalize-ucs2.ts --write");
  process.exit(1);
} else {
  console.log("YarrCanonicalizeUCS2.cpp is what YarrCanonicalizeUCS2.js writes from ../ucd");
}
