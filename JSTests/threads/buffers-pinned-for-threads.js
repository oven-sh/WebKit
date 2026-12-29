//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useExecutableAllocationFuzz=false")
load("./resources/harness.js", "caller relative");

const size = 1 << 18;
const onThread = func => new Thread(func).join();
const makeResizable = () => new Uint8Array(new ArrayBuffer(size, { maxByteLength: 2 * size }));

function pinned(array) {
    $vm.setPinnedForThreads(array.buffer, true);
    return array.fill(7);
}

for (const make of [() => new Uint8Array(16), () => new Uint8Array(size), makeResizable]) {
    for (const method of ["transfer", "transferToFixedLength"]) {
        for (const newLength of [undefined, 0, 8, size + 1]) {
            const transfer = ({ buffer }) => {
                const result = buffer[method](newLength);
                const bytes = new Uint8Array(result);
                return String([result.byteLength, result.resizable, result.maxByteLength, bytes.indexOf(0), bytes.lastIndexOf(7)]);
            };
            const expected = transfer(make().fill(7));

            // Other threads get a copy, and the root detaches it.
            const array = pinned(make());
            shouldBe(onThread(() => transfer(array)), expected);
            shouldBe(onThread(() => onThread(() => transfer(array))), expected);
            shouldBe(array.at(-1), 7);
            shouldBe(transfer(array), expected);
            assert(array.buffer.detached);

            const released = pinned(onThread(make));
            $vm.setPinnedForThreads(released.buffer, false);
            shouldBe(onThread(() => transfer(released)), expected);
            assert(released.buffer.detached);
        }
    }
}

{
    const array = pinned(makeResizable());
    const clone = onThread(() => structuredClone(array, { transfer: [array.buffer] }));
    clone.buffer.resize(size + 1);
    shouldBe(String([array.length, clone.subarray(size - 1)]), `${size},7,0`);
}

// Its pages stay however often it shrinks, and what was stored beyond its end is gone when it grows.
function testPages() {
    const array = pinned(makeResizable());
    const addressOf = $vm.ffiFunction({ args: ["ptr"], returns: "ptr" }, $vm.ffiFixture("ffi_echo_ptr"), "addressOf");
    const last = addressOf(array.subarray(-1));
    for (const length of [size / 2, 0, size, 1, 2 * size, 0]) {
        onThread(() => array.buffer.resize(length));
        shouldBe(array.length, length);
        shouldBe($vm.ffiRead(last, "u8"), length < size ? 7 : 0);
        $vm.ffiWrite(last, "u8", 7);
    }
}

// The copy is also resizable if a native call on another thread has pinned the buffer.
function testPinOfNativeCall() {
    const callThenWait = $vm.ffiFunction({ args: ["function", "ptr"], returns: "u32" }, $vm.ffiFixture("ffi_call_cb_then_wait"), "callThenWait");
    const flag = new Uint32Array(makeResizable().buffer);
    const thread = new Thread(() => {
        try {
            callThenWait($vm.ffiCallback({ args: [], returns: "ptr" }, () => flag), flag);
        } finally {
            Atomics.store(flag, 0, 2);
        }
    });
    while (!Atomics.load(flag, 0)) { }
    try {
        shouldBe(flag.buffer.transfer().maxByteLength, 2 * size);
    } finally {
        Atomics.store(flag, 0, 2);
    }
    thread.join();
}

if ($vm.useJIT()) {
    testPages();
    testPinOfNativeCall();
}
