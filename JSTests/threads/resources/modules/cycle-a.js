import { b } from "./cycle-b.js";
export * from "./leaf.js";
didRun("cycle-a");
export const a = "a";
export const both = () => a + b;
