// One thread changes the property `y` of a random prototype chain in one step, while another reads it and lists the keys.
// Whoever has seen the change in one way must see it in every other.
//
// Run it with the loop at the top of compile-race-fuzzer.js, but with --useConcurrentJIT=0 and -e "seed = $seed; seconds = 3".
// `kind` is a key of `kinds`, and is chosen by the seed if it is not set. Those that step need Linux on x86-64 and idle cores.
//
// The last line counts the programs, and those in which the two threads came between each other.

let state = seed * 2654435761 >>> 0 || 1;
function random(limit) {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % limit;
}
const pick = list => list[random(list.length)];
const mostly = (usual, others) => random(2) ? usual : pick(others);

// For the generated code.
const hide = (o, key) => Object.defineProperty(o, key, { value: 0, writable: true, configurable: true });
function makePolyProto(proto) {
    function make() {
        function C() { }
        C.prototype = Object.create(proto);
        return new C;
    }
    for (let i = 0; i < 20; ++i)
        hide(make(), "poly").poly;
    return make();
}

const makeHolder = () => mostly("{ }", [
    "Object.create(null)", "(class { m() { } }).prototype", "(function () { }).prototype", "function () { }", "class { }", "new Array", "new Map",
    "new Error", "/a/", "new Uint8Array(0)", "makePolyProto({ })", "createGlobalObject().Object.prototype", "createGlobalObject().globalThis",
]);
const makeHeir = proto => mostly(`Object.create(${proto})`, [
    `({ __proto__: ${proto} })`, `({ __proto__: ${proto}, own: 1 })`, `makePolyProto(${proto})`, `new Proxy(Object.create(${proto}), { })`,
    ...["{ }", "new Array", "Array.of(1)", "function () { }", "new Map"].map(o => `Object.setPrototypeOf(${o}, ${proto})`),
]);
// What has happened to an object decides what guards the cached keys: watchpoints, the structures of the chain, or nothing.
const history = o => pick([
    "", "list(object);", "list(object);", `hide(${o}, "more");`, `${o}.other = 1;`, `${o}.gone = 1; delete ${o}.gone;`,
    `for (let i = 0; i < ${pick([20, 200])}; ++i) hide(${o}, "h" + i);`,
    `hide(${o}, "more"); $vm.to${pick(["Cacheable", "Uncacheable"])}Dictionary(${o});`,
]);
const data = (value, enumerable) => `{ value: ${value}, enumerable: ${enumerable}, writable: true, configurable: true }`;
const accessor = (value, enumerable) => `{ get: () => ${value}, enumerable: ${enumerable}, configurable: true }`;

const read = () => mostly("holder.y", ["object.y", "object.y", "h.y", "o.y", "h[key]", "Reflect.get(o, key)"]);
const forIn = o => pick([`for (const k in ${o}) r += k === "y";`, `for (const k in ${o}) if (k === "y") { r = 1; break; }`, `for (const k in ${o}) { o[k]; r += k === "y"; }`]);
const list = () => random(3) ? forIn(pick(["o", "object"])) : pick([
    forIn("h"), forIn("Object.create(h)"), forIn("({ __proto__: o })"), "r = +Object.keys(h).includes(key);", "r = +Object.hasOwn({ ...h }, key);",
    "r = +Object.prototype.propertyIsEnumerable.call(h, key);", "r = +!!Object.getOwnPropertyDescriptor(h, key)?.enumerable;",
]);

let programs = 0;
let source;
// `change` is called with 1, 2 and so on, or with 0 to compile it. Some programs share their structures with earlier ones, whose watchpoints have fired.
function makeProgram(descriptor, change) {
    const limit = name => pick(["", "", "", `noFTL(${name});`, `noDFG(${name});`]);
    const isPrototype = random(10);
    source = `/* ${programs} */
        const key = "y", holder = ${makeHolder()};
        ${pick(["", `hide(holder, "only${programs}");`, 'for (let i = 0; i < 20; ++i) hide(holder, "b" + i);'])}
        const middle = ${isPrototype ? pick(["holder", makeHeir("holder")]) : "holder"}, object = ${isPrototype ? makeHeir("middle") : "holder"};
        function list(o) { for (const k in o); }
        ${random(2) ? `Object.defineProperty(holder, key, ${data(0, random(2))});` : ""}
        ${history("holder")} ${history(pick(["middle", "object"]))}
        ${descriptor ? `Object.defineProperty(holder, key, ${descriptor});` : "delete holder.y;"}
        ${random(3) ? "" : history(pick(["holder", "middle", "object"]))}
        function readY(h, o) { return ${read()}; }
        function listsY(h, o) { let r = 0; ${list()} return r; }
        noInline(readY); noInline(listsY); ${limit("readY")} ${limit("listsY")}
        return { holder, middle, object, readY, listsY, change(n) { if (n) { ${change} } } };`;
    return new Function(source)();
}

function look(program, name) { return program[name](program.holder, program.object); }
noInline(look);
noDFG(look);

function check(condition, message) {
    if (!condition)
        throw new Error(`WRONG ${message}`);
}

// A program with one change, and a function that looks at it and says whether the change has been seen by now.
function makeSingleChange() {
    const wasEnumerable = +!random(3);
    const isEnumerable = 1 - wasEnumerable;
    const before = { readY: 0, listsY: wasEnumerable };
    const after = { readY: 1, listsY: isEnumerable };
    let descriptor = (random(5) ? data : accessor)(0, wasEnumerable);
    const next = pick([data(1, isEnumerable), accessor(1, isEnumerable), ...["", "writable: false", "configurable: false"].map(more => `{ value: 1, enumerable: ${isEnumerable}, ${more} }`)]);
    let change = pick([`Object.defineProperty(holder, "y", ${next});`, `Reflect.defineProperty(holder, key, ${next});`, `Object.defineProperties(holder, { y: ${next} });`]);
    if (!random(6))
        change = wasEnumerable ? change : pick(["Object.prototype.__defineGetter__.call(holder, key, () => 1);", "new class extends function () { return holder; } { y = 1; };"]);
    else if (!random(4)) {
        change = wasEnumerable ? "delete holder.y;" : pick([change, "holder.y = 1;", "Object.assign(holder, { y: 1 });"]);
        (wasEnumerable ? after : before).readY = undefined;
        if (!wasEnumerable)
            descriptor = null;
    }
    const program = makeProgram(descriptor, change);
    let seenBy = null;
    program.see = name => {
        const result = look(program, name);
        if (result === after[name])
            return seenBy ??= name;
        check(result === before[name], `${name} gives ${result}`);
        check(!seenBy, `${name} gives the old ${result} after ${seenBy} has seen the change`);
    };
    const calls = pick([3, 100, 1500, 1500]);
    const listsEarly = random(8);
    program.warmUp = () => {
        for (let i = 0; i < calls; ++i)
            check(!(listsEarly && program.see("listsY")) && !program.see("readY"), "before the change");
    };
    program.seeEnd = () => check(program.see("listsY") && program.see("readY"), "after the change");
    return program;
}

// The first two are for $vm.meetBetweenInstructions().
const words = new Int32Array(new SharedArrayBuffer(16));
const [countdown, request, isReady, isOver] = [0, 1, 2, 3];

// Steps through `action`. The other thread calls `meet` after `first` instructions, and again after as many as that returns.
function step(action, first, { prepare, meet, finish }) {
    words.fill(0);
    const other = new Thread(() => {
        try {
            prepare?.();
        } finally {
            Atomics.store(words, isReady, 1);
        }
        while (!Atomics.load(words, isOver)) {
            if (Atomics.compareExchange(words, request, 1, 2) !== 1)
                continue;
            words[countdown] = meet();
            Atomics.store(words, request, 0);
        }
        finish();
    });
    while (!Atomics.load(words, isReady)) { }
    words[countdown] = first;
    try {
        $vm.meetBetweenInstructions(words, true, true);
        action();
    } finally {
        $vm.meetBetweenInstructions();
        Atomics.store(words, isOver, 1);
        other.join();
    }
}

// Each runs a program, and says whether the threads came between each other.
const kinds = {
    // The reader looks every few instructions of the change. As soon as it sees the change in one way, it tries the other.
    stepChange() {
        const program = makeSingleChange();
        const [first, second] = random(4) ? ["readY", "listsY"] : ["listsY", "readY"];
        const distance = 1 + random(8);
        let looksLeft = 1 + random(4);
        let hasMet = false;
        program.change(0);
        step(() => program.change(1), 1 + random(8), {
            prepare: program.warmUp,
            meet() {
                if (!program.see(first))
                    return distance;
                hasMet ||= !Atomics.load(words, isOver);
                program.see(second);
                return --looksLeft && distance;
            },
            finish: program.seeEnd,
        });
        program.seeEnd();
        return hasMet;
    },

    // The whole change comes between two instructions of the listing, which must not leave old keys in the cache.
    stepListing() {
        const program = makeSingleChange();
        const listsToo = random(2);
        let hasMet = false;
        function change() {
            program.change(1);
            if (listsToo)
                look(program, "listsY");
        }
        program.change(0);
        program.warmUp();
        if (random(2))
            hide(program[pick(["holder", "middle", "object"])], "late");
        step(() => program.see("listsY"), 1 + random(pick([400, 1500, 6000])), {
            prepare: () => program.change(0),
            meet() {
                hasMet = true;
                change();
                return 0;
            },
            finish: () => hasMet || change(),
        });
        program.seeEnd();
        return hasMet;
    },

    // The value counts up, and is odd while the property is enumerable. A fourth thread takes the locks of the chain in other orders.
    race() {
        const program = makeProgram(data(0, 0), `Object.defineProperty(holder, "y", ${random(4) ? "" : `n & 2 ? ${accessor("n", "n & 1")} : `}${data("n", "n & 1")});`);
        const { holder, middle, object } = program;
        const unrelated = Object.getPrototypeOf(Object.create({ z: 0 }));
        const protos = [middle, Object.create(middle)];
        const disturb = pick([
            () => { },
            i => Object.defineProperty(unrelated, "z", { value: i, enumerable: i & 1 }),
            i => Object.defineProperty(i & 2 ? middle : object, "z", { value: i, writable: i & 1, configurable: true }),
            i => Reflect.setPrototypeOf(object, protos[i & 1]),
            () => Object.assign({ }, holder, object),
            i => i & 1023 || edenGC(),
        ]);
        source += `\n// ${disturb}`;
        const pause = pick([0, 1e-5, 1e-4, 2e-3]);
        const end = preciseTime() + 0.05;
        function reader() {
            let overlaps = 0;
            while (preciseTime() < end) {
                const before = look(program, "readY");
                const isListed = look(program, "listsY");
                const after = look(program, "readY");
                check(after > before || after === before && isListed === (before & 1), `listsY gives ${isListed} between the values ${before} and ${after}`);
                overlaps += after > before;
            }
            return overlaps;
        }
        const threads = [reader, reader, () => { for (let i = 0; preciseTime() < end; ++i) disturb(i); }].map(body => new Thread(body));
        for (let n = 1; preciseTime() < end; ++n) {
            for (const next = preciseTime() + pause; preciseTime() < next;) { }
            program.change(n);
        }
        return threads.map(thread => thread.join()).some(Boolean);
    },
};

const name = globalThis.kind ?? Object.keys(kinds)[seed % Object.keys(kinds).length];
printErr(`kind ${name}`);
new Thread(() => { }).join();

let meetings = 0;
try {
    for (const end = preciseTime() + seconds; preciseTime() < end; ++programs)
        meetings += kinds[name]();
} catch (error) {
    print(source);
    throw error;
}
print("done", programs, meetings);
