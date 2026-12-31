import("./constants.mjs").then(namespace => { globalThis.constants = namespace; });
drainMicrotasks();
