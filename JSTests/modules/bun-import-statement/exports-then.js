export const calls = [];
export function then(resolve) { calls.push("then"); resolve("import() has called then"); }
export let value = 1;
export function increment() { ++value; }
