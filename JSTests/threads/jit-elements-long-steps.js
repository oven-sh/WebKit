//@ slow!
//@ skip unless $hostOS == "linux" and $architecture == "x86_64"
//@ $skipModes.merge([:default, :no_jit_destroy_vm, :small_heap, :collect_continuously]) # They have no JIT code to step through.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// A meeting ends after a millisecond. So the reader goes on in the middle of a longer change, from each of its instructions in turn.
const words = new Int32Array(new SharedArrayBuffer(12));
const countdown = 0, request = 1, hasFinished = 2;
const box = { change: null };
const changer = new Thread(() => {
    for (let state; (state = Atomics.compareExchange(words, request, 1, 2)) !== 3;) {
        if (state !== 1)
            continue;
        try {
            box.change();
        } catch (error) {
            box.error = error;
        }
        Atomics.store(words, request, 0);
        Atomics.store(words, hasFinished, 1);
    }
});

function test(body, { make, change, isRight }) {
    const out = filled(2, 0);
    let place = 1;
    // A system call ends the stepping too.
    for (let misses = 0, read; misses < 5;) {
        const array = make(), last = array.length - 1;
        // Its exits would make it another kind of read.
        if (!read || reoptimizationRetryCount(read))
            read = optimized("a, last, out", body, func => func(array, last, out));
        box.change = () => change(array);
        words[hasFinished] = 0;
        words[countdown] = place;
        $vm.meetBetweenInstructions(words);
        const result = read(array, last, out);
        $vm.meetBetweenInstructions();
        const hasMet = !words[countdown];
        while (hasMet && !Atomics.load(words, hasFinished)) { }
        if (box.error)
            throw box.error;
        assert(isRight(result, out), `${body} gives ${result} and ${out} beside ${change}, at instruction ${place}`);
        misses = hasMet ? 0 : misses + 1;
        place += hasMet;
    }
    assert(place > 10, `${body} was not stepped through`);
}
noDFG(test);

try {
    const long = filled(1 << 22, 0);
    const fill = { make: () => long, change: array => array.fill(array[0] + 1), isRight: (difference, out) => difference >= 0 && out[1] >= out[0] };
    test("const first = a[0]; return a[last] - first;", fill);
    test("a[1] = 0; const first = a[0]; return a[last] - first;", fill);
    test("out[0] = a[0]; out[1] = a[last]; return 0;", fill);

    const items = filled(1 << 16, 1);
    items.push("x");
    const prototype = [, , "inherited"];
    for (const adjust of [array => array, array => Object.setPrototypeOf(array, prototype)]) {
        const make = () => {
            const array = filled(2 * items.length, 1);
            // This leaves the room for the items.
            while (array.length > 1)
                array.pop();
            return adjust(array);
        };
        test("return a.length;", { make, change: array => array.push(...items), isRight: length => length === 1 || length === 1 + items.length });
    }

    // The last element is moved first, and a hole does not make the array longer.
    const size = 1 << 17;
    const makeWithHoleAtEnd = (value, room, parent = prototype) => () => {
        const array = filled(size + room, value);
        array.length = size;
        delete array[size - 1];
        return Object.setPrototypeOf(array, parent);
    };
    const unshift = array => array.unshift(7, 8);
    for (const [change, value, room] of [[unshift, 1, 2], [unshift, 1.5, 0], [array => array.splice(0, 1, 7, 8, 9), "x", 2]])
        test("return a.length;", { make: makeWithHoleAtEnd(value, room), change, isRight: length => length === size || length === size + 2 });
    const exotic = Object.setPrototypeOf(function () { return arguments; }("p"), Object.setPrototypeOf(function (p) { return (() => p, arguments); }("p"), prototype));
    test("return a.length;", { make: makeWithHoleAtEnd(1, 2, exotic), change: unshift, isRight: length => length === size || length === size + 2 });

    // A butterfly that the array outgrows keeps the length that it had then.
    const makeEmpty = () => Reflect.construct(Array, []);
    noDFG(makeEmpty);
    const few = filled(40, 1);
    for (const change of [array => array.push(...few), array => array.unshift(...few), array => array.splice(0, 0, ...few)])
        test("return a.length;", { make: makeEmpty, change, isRight: length => !length || length === few.length });
    test("return a.length;", { make: () => Object.setPrototypeOf(Reflect.construct(Array, [2]), exotic), change: array => array.unshift(...few), isRight: length => length === 2 || length === 2 + few.length });
    for (const parent of [Array.prototype, Object.setPrototypeOf(function () { return arguments; }(), Array.prototype)]) {
        const make = () => Object.setPrototypeOf(Object.assign(Reflect.construct(Array, [90001]), { length: 90000 }), parent);
        test("return a.length === last + 1 || Reflect.get(a, 0) === 7;", { make, change: array => array.unshift(7), isRight: isWhole => isWhole });
    }
} finally {
    Atomics.store(words, request, 3);
    changer.join();
}
