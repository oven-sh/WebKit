//@ requireOptions("--forceDiskCache=0")
import { shouldBe } from "./resources/assert.js";
import { value } from "./bun-import-statement/same-text.by-host.js";
import { direct, made } from "./bun-import-statement/evaluates.by-host.js";

asyncTestStart(1);

const unknown = `SyntaxError: Unexpected identifier 'statement'. "import." can only be followed with meta`;
const oneArgument = `SyntaxError: Unexpected token ','. import.statement expects one argument`;

shouldBe(value, 3);
for (const [name, expected] of [["same-text", unknown], ["escaped.by-host", unknown.replace("sta", "st\\u0061")], ["two-arguments.by-host", oneArgument]])
    shouldBe(await import(`./bun-import-statement/${name}.js`).then(() => null, error => String(error).slice(0, expected.length)), expected);

for (const parse of [direct, made, checkModuleSyntax, checkScriptSyntax]) {
    let message;
    try {
        parse(`import.statement("./exports-then.js")`);
    } catch (error) {
        message = String(error).slice(0, unknown.length);
    }
    shouldBe(message, unknown);
}

asyncTestPassed();
