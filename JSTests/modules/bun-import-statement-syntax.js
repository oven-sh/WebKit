//@ requireOptions("--forceDiskCache=0")
import { shouldBe } from "./resources/assert.js";
import { value } from "./bun-import-statement/same-text.by-host.js";
import { direct, made } from "./bun-import-statement/evaluates.by-host.js";

asyncTestStart(1);

shouldBe(value, 3);
shouldBe(await import("./bun-import-statement/same-text.js").then(() => null, error => error.name), "SyntaxError");

for (const parse of [direct, made, checkModuleSyntax, checkScriptSyntax]) {
    let name;
    try {
        parse(`import.statement("./exports-then.js")`);
    } catch (error) {
        name = String(error).split(":")[0];
    }
    shouldBe(name, "SyntaxError");
}

asyncTestPassed();
