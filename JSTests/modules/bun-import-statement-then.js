import { shouldBe } from "./resources/assert.js";
import { loaded, called } from "./bun-import-statement/imports.by-host.js";
import * as exports from "./bun-import-statement/exports-then.js";

asyncTestStart(1);

shouldBe(loaded[0], exports);
exports.increment();
shouldBe(loaded[0].value, 2);
shouldBe(loaded[1].value, 3);
shouldBe(called, "import() has called then");
shouldBe(exports.calls.join(), "then");

shouldBe(await import("./bun-import-statement/imports-what-throws.by-host.js").then(() => null, String), "RangeError: its own error");

const tampers = await import("./bun-import-statement/tampers.by-host.js");
shouldBe(tampers.loaded[0], exports);
shouldBe(tampers.seenByThen, "");
shouldBe(exports.calls.join(), "then");

asyncTestPassed();
