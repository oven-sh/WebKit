export function then() { throw new Error("then was called"); }
throw new RangeError("its own error");
