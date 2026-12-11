// Ways for a new object to get from one thread to another: [make the holder, put the object in, get it out].
// `put` runs on a second thread. If it returns something, that is published as the thread's result and given to `get` in place of the holder.
function publicationRoutes() {
    const object = () => ({ x: null });
    const list = () => [{}, {}, {}];
    const none = () => null;
    const x = holder => holder.x;
    const found = items => [...items].find(item => item?.inner);
    class Private { #x; put(value) { this.#x = value; } get() { return this.#x; } }
    const caught = action => { try { action(); } catch (error) { return error; } };
    return {
        result: [none, (h, v) => v, v => v],
        overwrite: [object, (h, v) => { h.x = v; }, x],
        add: [() => ({}), (h, v) => { for (const key of "abcdefghijklmnopx") h[key] = v; }, x],
        dictionary: [() => { const h = { a: 1, b: 2 }; delete h.a; return h; }, (h, v) => { h.x = v; }, x],
        define: [object, (h, v) => { Object.defineProperty(h, "x", { value: v }); }, x],
        getter: [object, (h, v) => { Object.defineProperty(h, "x", { get: () => v }); }, x],
        assign: [() => ({}), (h, v) => { Object.assign(h, { w: 1, x: v }); }, x],
        reflect: [object, (h, v) => { Reflect.set(h, "x", v); }, x],
        forIn: [object, (h, v) => { for (const key in h) h[key] = v; }, x],
        proxy: [() => new Proxy(object(), {}), (h, v) => { h.x = v; }, x],
        privateField: [() => new Private, (h, v) => h.put(v), h => h.get()],
        staticField: [() => class { static x; }, (h, v) => { h.x = v; }, x],
        symbolKey: [() => ({}), (h, v) => { h[Symbol("new")] = v; }, h => h[Object.getOwnPropertySymbols(h)[0]]],
        global: [none, (h, v) => { globalThis.published = v; }, () => globalThis.published],
        variable: [() => { let held; return [v => { held = v; }, () => held]; }, (h, v) => h[0](v), h => h[1]()],
        variableOfSecondClosure: [object, (h, v) => { let other = 1; h.x = () => other++; return () => v; }, h => h()],
        variableStoredInBetween: [object, (h, v) => { let other = 1, held; h.x = () => other++; held = v; return () => () => held; }, h => h()()],
        variableStoredAfterwards: [object, (h, v) => { let held; h.x = () => held; held = v; }, h => h.x()],
        variableOfGenerator: [object, (h, v) => { const g = (function* (held) { let other = 1; h.x = () => other++; yield () => held; yield held; })(v); g.next(); return g; }, h => h.next().value],
        thisOfArrow: [none, (h, v) => (function () { return () => this; }).call(v), h => h()],
        fieldInitializer: [none, (h, v) => class { x = v; }, h => new h().x],
        argumentsObject: [() => (function (a) { return arguments; })(0), (h, v) => { h[0] = v; }, h => h[0]],
        atomicStore: [object, (h, v) => { Atomics.store(h, "x", v); }, x],
        atomicExchange: [object, (h, v) => { Atomics.compareExchange(h, "x", null, v); }, x],
        setPrototype: [object, (h, v) => { Object.setPrototypeOf(h, v); }, Object.getPrototypeOf],
        prototypeOfResult: [none, (h, v) => Object.create(v), Object.getPrototypeOf],
        classOfResult: [none, (h, v) => new (class { get x() { return v; } }), x],
        prototypeOfFunction: [() => function () { }, (h, v) => { h.prototype = v; }, h => Object.getPrototypeOf(new h)],
        element: [list, (h, v) => { h[1] = v; }, found],
        elementOfNumbers: [() => [1.5, 2.5], (h, v) => { h[1] = v; }, found],
        sparse: [list, (h, v) => { h[1e7] = v; }, h => h[1e7]],
        push: [list, (h, v) => { for (let i = 0; i < 100; i++) h.push(i == 50 ? v : i); }, found],
        pushSeveral: [list, (h, v) => { h.push(1, v); }, found],
        pushSpread: [list, (h, v) => { h.push(...[1, v].slice()); }, found],
        unshift: [list, (h, v) => { h.unshift(v); }, found],
        splice: [list, (h, v) => { h.splice(1, 1, v, v); }, found],
        fill: [list, (h, v) => { h.fill(v); }, found],
        mapValue: [() => new Map, (h, v) => { for (let i = 0; i < 100; i++) h.set(i, i == 50 ? v : i); }, h => h.get(50)],
        mapKey: [() => new Map([[{}, 1]]), (h, v) => { h.set(v, 1); }, h => found(h.keys())],
        mapOverwrite: [() => new Map([[1, {}]]), (h, v) => { h.set(1, v); }, h => h.get(1)],
        set: [() => new Set, (h, v) => { h.add(v); }, found],
        iterator: [none, (h, v) => new Set([v]).values(), found],
        weakMapSharedKey: [() => new WeakMap, (h, v) => { h.set(h, v); }, h => h.get(h)],
        weakMapKeyPublishedLater: [() => new WeakMap, (h, v) => { const key = {}; h.set(key, v); return [h, key]; }, ([h, key]) => h.get(key)],
        weakMapChain: [() => new WeakMap, (h, v) => { const a = {}, b = {}; h.set(b, v).set(a, b); return [h, a]; }, ([h, a]) => h.get(h.get(a))],
        weakMapPublishedBeforeKey: [object, (h, v) => { const key = {}; h.x = new WeakMap([[key, v]]); h.key = key; }, h => h.x.get(h.key)],
        weakRef: [none, (h, v) => new WeakRef(v), h => h.deref()],
        heldValue: [() => new FinalizationRegistry(() => { }), (h, v) => { h.register(h, v); }, none],
        bufferOfView: [() => new Uint8Array(8), (h, v) => { h.buffer.x = v; v.buffer = h.buffer; }, h => h.buffer.x],
        viewOfBuffer: [none, (h, v) => { v.buffer = new ArrayBuffer(8); v.buffer.x = v; return new Uint8Array(v.buffer); }, h => h.buffer.x],
        bound: [none, (h, v) => (a => a).bind(null, v), h => h()],
        lastIndex: [() => /a/g, (h, v) => { h.lastIndex = v; }, h => h.lastIndex],
        errorCause: [none, (h, v) => new Error("", { cause: v }), h => h.cause],
        errorFrames: [none, (h, v) => caught(v.thrower = () => { throw new Error(v.inner.text); }), h => { h.stack; }],
        template: [() => () => (strings => strings)`a${1}`, h => { h(); }, h => { h().raw.length; }],
        literal: [() => () => ["one", "two"], h => { h(); }, h => { h()[0].length; }],
        keys: [() => ({ some: 1, names: 2 }), h => { for (let i = 0; i < 3; i++) { Object.keys(h); for (const key in h); } }, h => { for (const key in h) key.length; Object.keys(h)[0].length; }],
        description: [() => Symbol("described"), h => { h.description; String(h); }, h => { h.description.length; }],
        generatorFrame: [() => { const h = (function* () { const v = yield; yield; yield v; })(); h.next(); return h; }, (h, v) => { h.next(v); }, h => h.next().value],
        resolve: [() => Promise.withResolvers(), (h, v) => { h.resolve(v); }, h => h.promise],
        reaction: [() => Promise.withResolvers(), (h, v) => { h.promise.then(() => { h.x = v; }); }, async h => { h.resolve(); await h.promise; return h.x; }],
        asyncFrame: [() => Promise.withResolvers(), (h, v) => { (async () => { await h.promise; h.x = v; })(); }, async h => { h.resolve(); await h.promise; return h.x; }],
        asyncFrameSavedAgain: [() => { const h = [Promise.withResolvers(), Promise.withResolvers()]; h.x = (async () => { const v = { inner: { text: "" + await h[0].promise } }; await h[1].promise; return v; })(); return h; }, h => { h[0].resolve(12); }, h => { h[1].resolve(); return h.x; }],
        all: [() => { const h = Promise.withResolvers(); h.x = Promise.all([h.promise]); return h; }, (h, v) => { h.resolve(v); }, async h => (await h.x)[0]],
        asyncGenerator: [() => (async function* () { const v = yield; yield; yield v; })(), (h, v) => { h.next(); h.next(v); }, async h => (await h.next()).value],
        disposable: [() => new DisposableStack, (h, v) => { h.adopt(v, held => { h.x = held; }); }, h => { h.dispose(); return h.x; }],
    };
}

// The second thread stays, and keeps the object alive, until the first has used it.
async function takePublicationRoute([make, put, get], collect, turn) {
    const holder = make();
    const state = { step: 0, given: undefined };
    const thread = new Thread(async () => {
        const value = { inner: { text: "made on " + Thread.current.id } };
        try {
            state.given = await put(holder, value);
            for (let i = 0; i < 10; i++)
                await 0;
            collect();
        } finally {
            Atomics.store(state, "step", 1);
            Atomics.notify(state, "step");
        }
        // The realm holds the ticket of waitAsync(), so that would publish this frame.
        while (Atomics.wait(state, "step", 1, turn ? 1 : Infinity) === "timed-out")
            await turn();
        return value.inner.text.length;
    });
    const ended = thread.asyncJoin();
    await Atomics.waitAsync(state, "step", 0).value;
    try {
        const value = await get(state.given ?? holder);
        if (value)
            value.inner.text += "!";
        collect();
    } finally {
        Atomics.store(state, "step", 2);
        Atomics.notify(state, "step");
    }
    await ended;
}
