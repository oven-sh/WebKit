export const seen = [];
for (const [holder, name, value] of [[Promise.prototype, "then", Promise.prototype.then], [Promise.prototype, "constructor", class extends Promise { }], [Promise, Symbol.species, Promise]])
    Object.defineProperty(holder, name, { get() { seen.push(String(name)); return value; }, configurable: true });
export const loaded = [await import.statement("./exports-then.js")];
export const seenByThen = seen.join();
