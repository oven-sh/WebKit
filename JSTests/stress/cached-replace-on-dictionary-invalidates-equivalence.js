// A cacheable dictionary structure belongs to one object. Optimized code can still watch one of its
// properties for replacement (an Equivalence condition). A replace store that any tier caches for that
// property must fire the watch, and a property whose replace was cached before the watch must refuse it.
// Structure keeps a WatchpointSet only for a property that something watches; a replace of any other
// property is one bit. Each block below takes one order of watch and replace, through one kind of store.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error('bad value: ' + actual + ', expected: ' + expected);
}
noInline(shouldBe);

// More than Structure::s_maxTransitionLength (128) added properties: the object gets a cacheable
// dictionary structure of its own. `first` has an inline offset and `f` the highest out-of-line one.
function makeProto() {
    let proto = { first: function () { return 1; } };
    for (let i = 0; i < 200; ++i)
        proto['p' + i] = i;
    proto.f = function () { return 1; };
    return proto;
}

function store(object, key, value) {
    object[key] = value;
}
noInline(store);

// The watch comes first: call() is optimized while proto.f is the first function.
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    for (let i = 0; i < 200; ++i)
        store(proto, 'p' + i, -i);
    store(proto, 'f', function () { return 2; });
    shouldBe(call(object), 2);
    shouldBe(proto.p199, -199);
}

// The cached store comes first: every property of proto, f included, has a cached replace before
// call() is optimized. The watch on f is refused, so call() loads f each time.
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    for (let i = 0; i < 200; ++i)
        store(proto, 'p' + i, -i);
    store(proto, 'f', function () { return 1; });
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    store(proto, 'f', function () { return 2; });
    shouldBe(call(object), 2);
}

// The same two orders for a property at an inline offset.
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.first(); }
    noInline(call);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    store(proto, 'first', function () { return 2; });
    shouldBe(call(object), 2);
}
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.first(); }
    noInline(call);
    store(proto, 'first', function () { return 1; });
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    store(proto, 'first', function () { return 2; });
    shouldBe(call(object), 2);
}

// Monomorphic put_by_id replace on a dictionary object, the Repatch and LLInt paths.
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    function replaceF(o, value) { o.f = value; }
    noInline(replaceF);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    replaceF(proto, function () { return 3; });
    shouldBe(call(object), 3);
    for (let i = 0; i < testLoopCount; ++i)
        replaceF(proto, function () { return 4; });
    shouldBe(call(object), 4);
}

// A replace that no tier caches (Object.assign), while the structure watches f. It is a bit for
// every property but f. Then optimized code asks to watch two of those properties, and they are replaced again.
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);

    let replacement = { first: function () { return 10; } };
    for (let i = 0; i < 200; ++i)
        replacement['p' + i] = function () { return 100 + i; };
    Object.assign(proto, replacement);
    shouldBe(call(object), 1);

    function callFirst(o) { return o.first(); }
    noInline(callFirst);
    function callLast(o) { return o.p199(); }
    noInline(callLast);
    for (let i = 0; i < testLoopCount; ++i) {
        shouldBe(callFirst(object), 10);
        shouldBe(callLast(object), 299);
    }
    Object.assign(proto, { first: function () { return 11; }, p199: function () { return 12; } });
    shouldBe(callFirst(object), 11);
    shouldBe(callLast(object), 12);

    Object.assign(proto, { f: function () { return 5; } });
    shouldBe(call(object), 5);
}

// A fresh object each time, so every store misses the megamorphic cache and caches its replace again.
{
    function fill() {
        let object = Object.create(null);
        for (let i = 0; i < 300; ++i)
            object['k' + i] = i;
        return object;
    }
    for (let round = 0; round < 20; ++round) {
        let object = fill();
        for (let pass = 1; pass <= 2; ++pass) {
            for (let i = 0; i < 300; ++i)
                store(object, 'k' + i, i * pass * 10);
        }
        let sum = 0;
        for (let i = 0; i < 300; ++i)
            sum += object['k' + i];
        shouldBe(sum, 897000);
    }
}
