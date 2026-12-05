//@ requireOptions("--useAsyncStackTrace=1")
let stack;
async function inner() {
    await 0;
    stack = new Error().stack;
}

$vm.setPromiseHooks(() => { });
for (const combinator of ["all", "allSettled", "any", "race"]) {
    async function middle() { await Promise[combinator]([inner()]); }
    async function outer() { await middle(); }
    outer();
    drainMicrotasks();
    if (!/^async middle@.*\nasync outer@/m.test(stack))
        throw new Error(`bad stack behind Promise.${combinator}(): ${stack}`);
}
