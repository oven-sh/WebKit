//@ slow!
//@ requireOptions("--useJSThreads=1", "--forcePolyProto=1")
load("./resources/harness.js", "caller relative");

function PolyProto() { this.own = 1; }
const makePolyProto = () => new PolyProto;

// What a thread has cached while one object was changed is right for another object.
for (let round = 0; round < 40; ++round) {
    const other = round & 1 ? { x: 2 } : { };
    const holder = { __proto__: other, x: 1 };
    const [changing, stable] = [makePolyProto(), makePolyProto()].map(object => Object.setPrototypeOf(object, holder));
    const shared = { done: false };
    inParallel(8, thread => {
        if (thread) {
            while (!Atomics.load(shared, "done")) {
                changing.x;
                shouldBe(stable.x, 1);
            }
            return;
        }
        for (let i = 0; i < testLoopCount * 20; ++i)
            Object.setPrototypeOf(changing, i & 1 ? holder : other);
        Atomics.store(shared, "done", true);
    });
}

// So are the cached names of for-in.
for (let round = 0; round < testLoopCount * 2; ++round) {
    const holder = { x: 1 };
    const other = { y: 1 };
    const changing = Object.setPrototypeOf(makePolyProto(), holder);
    const heir = Object.create(changing);
    const shared = { done: false };
    const names = () => {
        const result = [];
        for (const name in heir)
            result.push(name);
        return result.join();
    };
    inParallel(8, thread => {
        if (thread) {
            while (!Atomics.load(shared, "done"))
                names();
            return;
        }
        for (let i = 0; i < 2 * (1 + round % 40); ++i)
            Object.setPrototypeOf(changing, i & 1 ? holder : other);
        Atomics.store(shared, "done", true);
    });
    shouldBe(names(), "own,x");
}

// The object has or inherits the property at every moment.
function test(make, key)
{
    const holder = { [key]: 1 };
    const fresh = () => Object.assign(make(), holder);
    const shared = { object: fresh(), done: false };
    inParallel(8, thread => {
        if (thread) {
            while (!Atomics.load(shared, "done"))
                shouldBe(thread & 1 ? shared.object[key] : +(key in shared.object), 1);
            return;
        }
        for (let i = 0; i < testLoopCount * 200; ++i) {
            const object = shared.object = fresh();
            Object.setPrototypeOf(object, holder);
            delete object[key];
            object[key] = 1;
            Object.setPrototypeOf(object, null);
        }
        Atomics.store(shared, "done", true);
    });
}
test(() => ({ }), 0);
test(() => JSON, "x");
test(() => new Error, "x");
test(makePolyProto, "x");
test(makePolyProto, 0);
