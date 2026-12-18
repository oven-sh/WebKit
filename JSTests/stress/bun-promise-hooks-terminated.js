//@ runDefault
//@ runDefault("--useJIT=0")
let ran = false;
const run = () => { ran = true; };
const thenable = { then(resolve) { run(); resolve(); } };
const getter = { get then() { run(); } };
async function* generator() { run(); yield 1; run(); }
const iterable = { [Symbol.iterator]: () => ({ next() { run(); return { done: false }; }, get return() { run(); } }) };
class Derived extends Promise { }

const cases = [
    () => Promise.resolve().then(run),
    () => Promise.resolve(thenable),
    () => Promise.resolve(getter),
    () => Promise.resolve(Derived.resolve()),
    () => Derived.resolve().then(),
    () => Promise.reject().finally(run).catch(run),
    () => { const it = generator(); it.next(); it.next(); it.return(); it.throw().catch(run); },
    async () => { await getter; run(); for await (const value of iterable) break; },
];

let limit = 1;
for (const func of cases) {
    let isCutShort = true;
    for (let at = 1; isCutShort; ++at) {
        let calls = 0;
        const hook = () => {
            if (++calls !== at)
                return;
            ran = false;
            for (;;) { }
        };
        $vm.setPromiseHooks(hook, hook, hook, hook);
        try {
            $vm.callWithTimeLimit(() => { func(); drainMicrotasks(); }, limit);
            isCutShort = false;
        } catch { }
        $vm.setPromiseHooks();
        if (calls >= at && ran)
            throw new Error(`script ran behind call ${at} of a hook in ${func}`);
        if (isCutShort && calls < at) {
            // Too early: this machine needs more time.
            limit *= 2;
            --at;
        }
        drainMicrotasks();
    }
}
