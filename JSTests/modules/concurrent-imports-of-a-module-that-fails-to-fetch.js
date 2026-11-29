// A failed fetch is not shared: each import() call of the module is rejected in the order of the calls, each with an
// error object of its own, and the next import() fetches again.
const moduleUrl = "./concurrent-imports/no-such-module.js";

const order = [];
const errors = [];

await Promise.all(Array.from({ length: 5 }, (_, index) => import(moduleUrl).then(() => {
    throw new Error(`Import ${index} did not fail`);
}, error => {
    order.push(index);
    errors.push(error);
})));

if (order.join(",") != "0,1,2,3,4")
    throw new Error(`Unexpected order: ${order}`);

if (new Set(errors).size != errors.length)
    throw new Error("Two import() calls were rejected with one error object");

if (new Set(errors.map(error => String(error))).size != 1)
    throw new Error(`Unexpected errors: ${errors.map(error => String(error))}`);

let retried;
try {
    await import(moduleUrl);
} catch (error) {
    retried = error;
}

if (!retried || errors.includes(retried) || String(retried) != String(errors[0]))
    throw new Error(`Unexpected error of the import() that came after the failure: ${retried}`);
