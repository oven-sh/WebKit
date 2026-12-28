//@ requireOptions("--useJSThreads=1", "--useAwaitDictionary=1")
load("./resources/harness.js", "caller relative");
load("./resources/lockstep.js", "caller relative");
load("./resources/promises.js", "caller relative");

class Derived extends Promise { }

const kinds = [
    { name: "allKeyed", settle: "resolve", read: entry => entry },
    { name: "allSettledKeyed", settle: "resolve", read: entry => entry.value },
    { name: "allSettledKeyed", settle: "reject", read: entry => entry.reason },
];

for (const constructor of [Promise, Derived]) {
    for (const { name, settle, read } of kinds) {
        const make = () => {
            const elements = times(4, () => constructor.withResolvers());
            const item = { elements, ranOn: [] };
            const note = () => { item.ranOn.push(Thread.current.id); };
            item.result = constructor[name](Object.fromEntries(elements.map((element, i) => ["key" + i, element.promise])));
            item.result.then(note);
            (async () => note(await item.result))();
            return item;
        };
        const settleOnFourThreads = items => inLockstep(4, items, (item, thread) => {
            item.elements[thread][settle](thread);
            drainMicrotasks();
        });
        const check = item => shouldBe(Object.entries(outcomeOf(item.result).value).map(([key, entry]) => `${key}=${read(entry)}`).join(), "key0=0,key1=1,key2=2,key3=3");

        // The reactions wait for the thread that has added them.
        let items = times(100, make);
        settleOnFourThreads(items);
        for (const item of items)
            shouldBe(item.ranOn.length, 0);
        for (const item of items) {
            check(item);
            shouldBe(item.ranOn.join(), "0,0");
        }

        // Those of a thread that has ended run on the settlers, so they race.
        items = new Thread(times, 100, make).join();
        settleOnFourThreads(items);
        for (const item of items) {
            shouldBe(item.ranOn.length, 2);
            check(item);
        }
    }
}
