export const seen = [];
let reject;
const rejected = new Promise((_, no) => { reject = no; });
globalThis.childIsUnderWay = reject;
const child = import("./goes-on-child.js");
await Promise.all([child, rejected]).catch(() => { });
export { child };
