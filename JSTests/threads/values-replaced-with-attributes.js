//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// One thread redefines a property with another value and other attributes, while the other looks it up for the first time. Whatever that one remembers must not outlive the change.
const kinds = {
    toStringTag: {
        key: Symbol.toStringTag, old: "old", new: "new",
        look: object => Object.prototype.toString.call(object).slice("[object ".length, -1),
    },
    toPrimitive: {
        key: Symbol.toPrimitive, old: () => "old", new: () => "new",
        look: object => `${object}`,
    },
    valueOf: {
        key: "valueOf", old: () => "old", new: () => "new",
        look: object => object + "",
    },
    toJSON: {
        key: "toJSON", old: () => "old", new: () => "new",
        look: object => JSON.parse(JSON.stringify(object)),
    },
};

const shared = { round: 0, done: 0, object: null, look: null };
const looker = new Thread(() => {
    for (let round = 1; ; round++) {
        while (Atomics.load(shared, "round") < round) { }
        if (!shared.object)
            return;
        shared.look(shared.object);
        Atomics.store(shared, "done", round);
    }
});

let round = 0;
for (const [name, kind] of Object.entries(kinds)) {
    let stale = 0;
    for (let i = 0; i < 2000; i++) {
        const prototype = { [kind.key]: kind.old };
        const object = Object.create(prototype);
        for (const key in object) { }
        JSON.stringify(object, null, []);
        shared.object = object;
        shared.look = kind.look;
        Atomics.store(shared, "round", ++round);
        for (let spins = i % 61; spins--;)
            Atomics.load(shared, "done");
        Object.defineProperty(prototype, kind.key, { value: kind.new, enumerable: false });
        while (Atomics.load(shared, "done") < round) { }
        stale += kind.look(object) !== "new";
    }
    shouldBe(`${name}: ${stale}`, `${name}: 0`);
}
shared.object = null;
Atomics.store(shared, "round", ++round);
looker.join();
