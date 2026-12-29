export const loaded = [await import.statement("./exports-then.js"), await import.statement("./exports-then-later.js")];
export const called = await import("./exports-then.js");
