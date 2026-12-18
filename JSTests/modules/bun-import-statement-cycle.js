import { shouldBe } from "./resources/assert.js";

asyncTestStart(1);

// To what lies below it, a module that awaits `import.statement()` is an importer like one with the statement.
shouldBe((await import("./bun-import-statement/cycle.by-host.js")).below.ns.v, "hoisted");

// Two modules may be waiting for a statement at once.
shouldBe((await import("./bun-import-statement/outer.by-host.js")).below.ns.v, "outer");

// What awaits import() may go on without it, so its importers wait.
const { below } = await import("./bun-import-statement/goes-on.js");
await below.child;
shouldBe(below.seen.join(), "1");

asyncTestPassed();
