//@ requireOptions("--useConcurrentJIT=false")

// Each put function below first stores to a view of a resizable or growable buffer, so the array
// mode of its store says that the view may be resizable. Each test function loads an element of a
// view with a fixed length and then stores to the same element through its put function, which the
// DFG inlines. Local CSE resolves that store against the load. The DFG backend then compiles a
// store whose base is proven to have a fixed length and whose array mode still has the bit of its
// own profile.

function check(actual, expected, what, i) {
    if (actual !== expected)
        throw new Error(what + " at " + i + ": expected " + expected + " but got " + actual);
}

// After testLoopCount calls that each add one to element (i & 15).
function checkCounts(view, mask, what) {
    for (let i = 0; i < 16; ++i)
        check(view[i], ((testLoopCount >> 4) + ((testLoopCount & 15) > i ? 1 : 0)) & mask, what, i);
}

// The load proves the structure of an argument.
function putUint8(view, index, value) { view[index] = value; }
function testUint8(view, index) {
    let value = view[index];
    putUint8(view, index, value + 1);
    return value;
}
noInline(testUint8);

{
    let resizable = new Uint8Array(new ArrayBuffer(16, { maxByteLength: 32 }));
    for (let i = 0; i < testLoopCount; ++i)
        putUint8(resizable, i & 15, i);

    let fixed = new Uint8Array(16);
    for (let i = 0; i < testLoopCount; ++i)
        check(testUint8(fixed, i & 15), (i >> 4) & 255, "testUint8", i);
    checkCounts(fixed, 255, "testUint8 view");
}

// An element of four bytes.
function putInt32(view, index, value) { view[index] = value; }
function testInt32(view, index) {
    let value = view[index];
    putInt32(view, index, value + 1);
    return value;
}
noInline(testInt32);

{
    let resizable = new Int32Array(new ArrayBuffer(64, { maxByteLength: 128 }));
    for (let i = 0; i < testLoopCount; ++i)
        putInt32(resizable, i & 15, i);

    let fixed = new Int32Array(16);
    for (let i = 0; i < testLoopCount; ++i)
        check(testInt32(fixed, i & 15), i >> 4, "testInt32", i);
    checkCounts(fixed, -1, "testInt32 view");
}

// The store has seen a view of a growable SharedArrayBuffer.
function putGrowableShared(view, index, value) { view[index] = value; }
function testGrowableShared(view, index) {
    let value = view[index];
    putGrowableShared(view, index, value + 1);
    return value;
}
noInline(testGrowableShared);

{
    let growable = new Uint8Array(new SharedArrayBuffer(16, { maxByteLength: 32 }));
    for (let i = 0; i < testLoopCount; ++i)
        putGrowableShared(growable, i & 15, i);

    let fixed = new Uint8Array(16);
    for (let i = 0; i < testLoopCount; ++i)
        check(testGrowableShared(fixed, i & 15), (i >> 4) & 255, "testGrowableShared", i);
    checkCounts(fixed, 255, "testGrowableShared view");
}

// The view is allocated in the compiled function, so no check is needed to know its structure.
function putAllocated(view, index, value) { view[index] = value; }
function testAllocated(index) {
    let view = new Uint8Array(16);
    let value = view[index];
    putAllocated(view, index, value + index + 1);
    return view[index];
}
noInline(testAllocated);

{
    let resizable = new Uint8Array(new ArrayBuffer(16, { maxByteLength: 32 }));
    for (let i = 0; i < testLoopCount; ++i)
        putAllocated(resizable, i & 15, i);

    for (let i = 0; i < testLoopCount; ++i)
        check(testAllocated(i & 15), (i & 15) + 1, "testAllocated", i);
}

// The load and the store get the view from two loads of a property. They have one base only after local CSE.
function putProperty(view, index, value) { view[index] = value; }
function testProperty(object, index) {
    let value = object.view[index];
    putProperty(object.view, index, value + 1);
    return value;
}
noInline(testProperty);

{
    let resizable = new Uint8Array(new ArrayBuffer(16, { maxByteLength: 32 }));
    for (let i = 0; i < testLoopCount; ++i)
        putProperty(resizable, i & 15, i);

    let object = { view: new Uint8Array(16) };
    for (let i = 0; i < testLoopCount; ++i)
        check(testProperty(object, i & 15), (i >> 4) & 255, "testProperty", i);
    checkCounts(object.view, 255, "testProperty view");
}
