// A cacheable dictionary structure belongs to one object. Optimized code can still watch one of its
// properties for replacement (an Equivalence condition). A replace store that any tier caches for that
// property must fire the watch, and a property whose replace was cached before the watch must refuse it.
// Structure keeps a WatchpointSet only for a property that something watches; a replace of any other
// property is one bit. Each block below takes one order of watch and replace, through one kind of store.
//
// A wrong answer needs the DFG or the FTL, and the order of events is the same in each run only
// without the concurrent JIT.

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

// A by-val store is cached only when its key is an atom. Object.keys() gives atoms.
// 'p' + i does not, and such a store caches nothing.
function valueKeys(object) {
    return Object.keys(object).filter(key => key !== 'first' && key !== 'f');
}

// One key only: a put_by_val inline cache for that key (Repatch).
function storeF(object, value) {
    let key = 'f';
    object[key] = value;
}
noInline(storeF);

// Many structures and keys: the megamorphic cache (putMegamorphic).
function storeMegamorphic(object, key, value) {
    object[key] = value;
}
noInline(storeMegamorphic);
{
    let objects = [];
    for (let i = 0; i < 16; ++i) {
        let object = {};
        for (let j = 0; j <= i; ++j)
            object['w' + j] = j;
        objects.push(object);
    }
    let keys = Object.keys(objects[15]);
    for (let i = 0; i < testLoopCount; ++i) {
        let n = i % 16;
        storeMegamorphic(objects[n], keys[i % (n + 1)], i);
    }
}

function testWatchThenReplace(name, store) {
    let proto = makeProto();
    let object = Object.create(proto);
    let call = new Function('o', 'return o.' + name + '();');
    noInline(call);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    for (let key of valueKeys(proto))
        store(proto, key, -1);
    store(proto, name, function () { return 2; });
    shouldBe(call(object), 2);
    shouldBe(proto.p199, -1);
    store(proto, name, function () { return 3; });
    shouldBe(call(object), 3);
}

// The replace of every property, `name` included, is cached before call() is optimized. The watch of
// `name` is refused, so call() loads it each time. The later stores hit the cache and fire nothing.
function testReplaceThenWatch(name, store) {
    let proto = makeProto();
    let object = Object.create(proto);
    let call = new Function('o', 'return o.' + name + '();');
    noInline(call);
    for (let pass = 0; pass < 2; ++pass) {
        for (let key of valueKeys(proto))
            store(proto, key, -1);
        store(proto, name, function () { return 1; });
    }
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    store(proto, name, function () { return 2; });
    shouldBe(call(object), 2);
    let reader = new Function('o', 'return o.p150;');
    noInline(reader);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(reader(object), -1);
    store(proto, 'p150', -2);
    shouldBe(reader(object), -2);
}

// The megamorphic cache, for an out-of-line offset and for an inline one.
for (let name of ['f', 'first']) {
    testWatchThenReplace(name, storeMegamorphic);
    testReplaceThenWatch(name, storeMegamorphic);
}

// A put_by_val inline cache for one key.
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    storeF(proto, function () { return 2; });
    shouldBe(call(object), 2);
}
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    let one = function () { return 1; };
    for (let i = 0; i < testLoopCount; ++i)
        storeF(proto, one);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    storeF(proto, function () { return 2; });
    shouldBe(call(object), 2);
}

// A put_by_id inline cache in the Baseline JIT and above (Repatch). The LLInt does not cache a store
// to an object that is a prototype.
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
{
    let proto = makeProto();
    let object = Object.create(proto);
    function call(o) { return o.f(); }
    noInline(call);
    function replaceF(o, value) { o.f = value; }
    noInline(replaceF);
    let one = function () { return 1; };
    for (let i = 0; i < testLoopCount; ++i)
        replaceF(proto, one);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    replaceF(proto, function () { return 2; });
    shouldBe(call(object), 2);
}

// The put_by_id cache of the LLInt. The dictionary is not a prototype when the LLInt caches the
// replace of f. It becomes one after that, with the same structure, so the cached store still runs
// and fires nothing. The watch that call() asks for must be refused.
{
    let dictionary = makeProto();
    function replaceF(o, value) { o.f = value; }
    noInline(replaceF);
    replaceF(dictionary, function () { return 1; });
    replaceF(dictionary, function () { return 1; });
    let object = Object.create(dictionary);
    function call(o) { return o.f(); }
    noInline(call);
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(call(object), 1);
    replaceF(dictionary, function () { return 2; });
    shouldBe(call(object), 2);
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

// The offsets of a dictionary move when it is flattened after a delete. The bits and the sets of the
// structure from before the delete must not answer for the offsets after it.
{
    let proto = {};
    for (let i = 0; i < 600; ++i)
        proto['k' + i] = i;
    let object = Object.create(proto);
    let keys = Object.keys(proto);
    for (let i = 0; i < keys.length; i += 2)
        storeMegamorphic(proto, keys[i], i);
    delete proto.k10;
    proto.fresh = 7;

    let getters = [501, 503, 11].map(i => new Function('o', 'return o.k' + i + ';'));
    for (let getter of getters) {
        noInline(getter);
        for (let i = 0; i < testLoopCount; ++i)
            getter(object);
    }
    for (let pass = 1; pass <= 2; ++pass) {
        for (let i = 11; i < keys.length; ++i)
            storeMegamorphic(proto, keys[i], i + 10000 * pass);
    }
    storeMegamorphic(proto, 'fresh', 8);
    shouldBe(getters[0](object), 20501);
    shouldBe(getters[1](object), 20503);
    shouldBe(getters[2](object), 20011);

    let laterGetters = [501, 502, 12, 13].map(i => new Function('o', 'return o.k' + i + ';'));
    laterGetters.push(new Function('o', 'return o.fresh;'));
    for (let getter of laterGetters) {
        noInline(getter);
        for (let i = 0; i < testLoopCount; ++i)
            getter(object);
    }
    for (let i = 11; i < keys.length; ++i)
        Reflect.set(proto, keys[i], -i);
    Reflect.set(proto, 'fresh', 9);
    shouldBe(laterGetters[0](object), -501);
    shouldBe(laterGetters[1](object), -502);
    shouldBe(laterGetters[2](object), -12);
    shouldBe(laterGetters[3](object), -13);
    shouldBe(laterGetters[4](object), 9);
}

// A fresh dictionary each time: every first store misses the megamorphic cache and caches its replace.
{
    function fill() {
        let object = Object.create(null);
        for (let i = 0; i < 300; ++i)
            object['k' + i] = i;
        return object;
    }
    let keys = Object.keys(fill());
    for (let round = 0; round < 20; ++round) {
        let object = fill();
        for (let pass = 1; pass <= 2; ++pass) {
            for (let i = 0; i < 300; ++i)
                storeMegamorphic(object, keys[i], i * pass * 10);
        }
        let sum = 0;
        for (let i = 0; i < 300; ++i)
            sum += object[keys[i]];
        shouldBe(sum, 897000);
    }
}
