//@ requireOptions("--useDollarVM=1", "--useExecutableAllocationFuzz=false")

// Native code can keep the address of a typed array that it was passed. Compiling JS that uses the array as a constant must
// not move its storage. https://github.com/oven-sh/bun/issues/32054

if (!$vm.useJIT())
    quit();

// Compiles of some of these are still in flight at the first use of FFI.
const early = [];
for (let i = 0; i < 300; ++i) {
    const view = new Uint32Array(4);
    globalThis["early" + i] = view;
    const read = new Function("index", `return early${i}[index & 3] + early${i}.length`);
    noInline(read);
    early.push({ view, read });
}
for (const { read } of early) {
    for (let i = 0; i < 1000; ++i)
        read(i);
}

const addressOf = $vm.ffiFunction({ args: ["ptr"], returns: "ptr" }, $vm.ffiFixture("ffi_ptr_identity"), "ffi_ptr_identity");
const writeU32 = $vm.ffiFunction({ args: ["ptr", "u32"], returns: "void" }, $vm.ffiFixture("ffi_ptr_write_u32"), "ffi_ptr_write_u32");

const view = new Uint32Array(4);
const bytes = new Uint8Array(64);
const address = addressOf(view);
const addressOfBytes = addressOf(bytes);
for (const each of early)
    each.address = addressOf(each.view);

function readLengthAndElement(index) {
    return view[index & 3] + view.length;
}
noInline(readLengthAndElement);

function readOffsetAndLength() {
    return bytes.byteOffset + bytes.byteLength;
}
noInline(readOffsetAndLength);

function writeElement(index, value) {
    bytes[index & 63] = value;
}
noInline(writeElement);

for (let i = 0; i < testLoopCount; ++i) {
    // Through the address that native code took before the loop.
    writeU32(address, i);
    const result = readLengthAndElement(0);
    if (result !== i + 4)
        throw new Error("write " + i + " is not visible: " + result);
    if (readOffsetAndLength() !== 64)
        throw new Error("wrong byteOffset or byteLength");
    writeElement(i, i);
}

if (addressOf(view) !== address || addressOf(bytes) !== addressOfBytes)
    throw new Error("the storage moved");

for (const { view, read, address } of early) {
    for (let i = 0; i < 1000; ++i) {
        writeU32(address, i);
        if (read(0) !== i + 4)
            throw new Error("write " + i + " is not visible in a function that ran before the first use of FFI");
    }
    if (addressOf(view) !== address)
        throw new Error("the storage of a view that was used before the first use of FFI moved");
}

// An access to .buffer still moves it, and compiled code reads the new place.
view.buffer;
const addressOfBuffer = addressOf(view);
if (addressOfBuffer === address)
    throw new Error("the storage did not move");
function readAfterMove(index) {
    return view[index & 3] + view.length;
}
noInline(readAfterMove);
for (let i = 0; i < testLoopCount; ++i) {
    writeU32(addressOfBuffer, i);
    if (readLengthAndElement(0) !== i + 4 || readAfterMove(0) !== i + 4)
        throw new Error("write " + i + " is not visible after .buffer");
}
if (addressOf(view) !== addressOfBuffer)
    throw new Error("the storage moved after .buffer");
