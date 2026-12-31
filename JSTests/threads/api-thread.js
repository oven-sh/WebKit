//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Arguments and results are the same objects on both sides.
{
    const a = {}, b = [];
    const result = new Thread(function () {
        "use strict";
        return { self: this, args: [...arguments] };
    }, a, b, undefined).join();
    shouldBe(result.self, undefined);
    shouldBe(result.args.length, 3);
    shouldBe(result.args[0], a);
    shouldBe(result.args[1], b);
    shouldBe(new Thread((...args) => args.length, ...new Array(5000).fill(0)).join(), 5000);
    for (const value of [undefined, null, -0, NaN, 1n << 80n, Symbol(), "s", () => {}])
        shouldBe(new Thread(() => value).join(), value);
}

// Anything callable will do.
shouldBe(new Thread(Math.max, 1, 2).join(), 2);
shouldBe(new Thread(function (x) { return this.y + x; }.bind({ y: 1 }), 2).join(), 3);
shouldBe(new Thread(new Proxy(() => 1, { apply: () => 2 })).join(), 2);
shouldThrow(() => new Thread(class {}).join(), TypeError);
for (const notCallable of [undefined, null, 1, "1", {}])
    shouldThrow(() => new Thread(notCallable), TypeError);

// It is a closure.
{
    let variable = 1;
    new Thread(() => { variable++; }).join();
    shouldBe(variable, 2);
}

// join() rethrows the same value, every time and on any thread, with the stack of the thread that threw it.
{
    let thrown;
    const thread = new Thread(function outer() {
        (function inner() { throw thrown = new RangeError("x"); })();
    });
    const error = shouldThrow(() => thread.join(), RangeError);
    shouldBe(error, thrown);
    assert(/inner[^]*outer/.test(error.stack), error.stack);
    assert(!error.stack.includes("shouldThrow"), error.stack);
    for (const each of inParallel(3, () => shouldThrow(() => thread.join(), RangeError)))
        shouldBe(each, thrown);

    let didThrow = false;
    try {
        new Thread(() => { throw undefined; }).join();
    } catch (value) {
        didThrow = value === undefined;
    }
    assert(didThrow);
}

// Each has a stack of its own.
{
    const recurse = () => recurse() + 1;
    inParallel(3, () => shouldThrow(recurse, RangeError));
}

// Thread.current and id.
{
    const main = Thread.current;
    assert(main instanceof Thread);
    shouldBe(Thread.current, main);
    shouldBe(main.id, 0);
    const ids = new Set([0]);
    for (let i = 0; i < 20; i++) {
        const thread = new Thread(() => Thread.current);
        shouldBe(thread.join(), thread);
        assert(Number.isInteger(thread.id) && !ids.has(thread.id));
        ids.add(thread.id);
    }
    shouldThrow(() => main.join(), Error);
    new Thread(() => {
        shouldThrow(() => Thread.current.join(), Error);
        shouldThrow(() => main.join(), Error);
    }).join();
}

// Threads run at the same time. Neither of these can finish by taking turns at calls that block.
{
    const turn = { value: 0 };
    inParallel(2, index => {
        for (let next = index; next < 20; next += 2) {
            while (Atomics.load(turn, "value") !== next) { }
            Atomics.store(turn, "value", next + 1);
        }
    });
    shouldBe(turn.value, 20);
}

// A thread can start threads, and does not wait for them.
{
    const sum = depth => depth ? [new Thread(sum, depth - 1), new Thread(sum, depth - 1)].reduce((total, thread) => total + thread.join(), 0) : 1;
    shouldBe(sum(2), 4);

    const latch = new Latch;
    const grandchild = new Thread(() => new Thread(() => { latch.wait(); return "late"; })).join();
    latch.open();
    shouldBe(grandchild.join(), "late");
}

// Nothing has to refer to a thread for it to run.
{
    const start = new Latch, done = new Latch;
    let seen;
    new Thread(argument => { start.wait(); seen = argument.text; done.open(); }, { text: "a".repeat(3) });
    fullGC();
    start.open();
    done.wait();
    shouldBe(seen, "aaa");
}

// One realm.
{
    class Foo {}
    const symbol = Symbol.for("registered");
    const made = new Thread(() => {
        globalThis.addedByThread = 1;
        Array.prototype.polyfill = () => 2;
        return { global: globalThis, array: [], foo: new Foo, symbol: Symbol.for("registered"), evaluated: (0, eval)("Object") };
    }).join();
    shouldBe(made.global, globalThis);
    shouldBe(Object.getPrototypeOf(made.array), Array.prototype);
    assert(made.foo instanceof Foo);
    shouldBe(made.symbol, symbol);
    shouldBe(made.evaluated, Object);
    shouldBe(addedByThread, 1);
    shouldBe([].polyfill(), 2);
}

// The last match is per thread, and not left over for the next one.
/(main)/.exec("main");
shouldBe(new Thread(() => { /(one)/.exec("one"); return RegExp.$1; }).join(), "one");
shouldBe(new Thread(() => RegExp.$1).join(), "");
shouldBe(RegExp.$1, "main");
