import { a } from "./cycle-a.js";
export * from "./leaf.js";
didRun("cycle-b");
export const b = "b";
export const both = () => a + b;
