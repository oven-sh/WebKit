//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

// [[Set]] asks its receiver for the property and then defines only the value. After a deletion in between, that would make a read-only, permanent property.
function storeWhileDeleting(object, store) {
    for (const key of ["key", 0])
        race(3000, () => assert(Reflect.deleteProperty(object, key)), () => assert(store(key)));
}
for (const wrap of [
    object => new Proxy(object, {}),
    object => new Proxy(new Proxy(object, {}), { __proto__: null }),
    object => new Proxy(object, { set: (target, key, value, receiver) => Reflect.set(target, key, value, receiver) }),
]) {
    const object = {}, proxy = wrap(object);
    storeWhileDeleting(object, key => Reflect.set(proxy, key, 1));
}
storeWhileDeleting(globalThis, key => Reflect.set({}, key, 1, globalThis));

let victim = {};
race(1000, round => {
    const object = victim = { a: 1, b: 1, c: 1, d: 1, e: 1 };
    (round & 1 ? Object.seal : Object.freeze)(new Proxy(object, {}));
    shouldBe(Object.keys(object).length, 5);
}, () => {
    const object = victim;
    if (!Object.isExtensible(object))
        delete object.e;
});

// A trap that is known to be absent appears.
let proxy = new Proxy({ x: 1 }, {});
const get = () => 2;
race(600, round => {
    const handler = {}, current = proxy = new Proxy({ x: 1 }, handler);
    shouldBe(current.x + current.x, 2);
    switch (round % 3) {
    case 0:
        handler.get = get;
        break;
    case 1:
        Object.setPrototypeOf(handler, null).get = get;
        break;
    case 2:
        Object.setPrototypeOf(handler, { get });
    }
    shouldBe(current.x, 2);
}, () => assert(proxy.x && Object.keys(proxy).length));

const restrictedHandler = {};
proxy = new Proxy({ x: 1 }, restrictedHandler);
shouldBe(proxy.x, 1);
Thread.restrict(restrictedHandler);
for (const each of [proxy, new Proxy({ x: 1 }, restrictedHandler)]) {
    shouldBe(each.x, 1);
    new Thread(() => shouldThrow(() => each.x, ConcurrentAccessError)).join();
}

proxy = new Proxy({ x: 1 }, {});
shouldBe(proxy.x + proxy.x, 2);
new Thread(() => { Object.prototype.get = get; }).join();
shouldBe(proxy.x, 2);
