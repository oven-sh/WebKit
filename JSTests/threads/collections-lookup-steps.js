//@ slow!
//@ skip unless $hostOS == "linux" and $architecture == "x86_64"
//@ $skipModes.merge([:small_heap, :baseline_eager_small_heap, :collect_continuously]) # They would step through collections.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Lookups see a change of a Map or a Set as one step, between any two instructions of the change or of the lookup.
const words = new Int32Array(new SharedArrayBuffer(8));
const [countdown, request] = [0, 1], [isIdle, isRequested, hasBegun, shouldEnd] = [0, 1, 2, 3];
const { meetBetweenInstructions } = $vm;
// With one core each meeting takes a time slice, so a pass is cut short. That does not happen while they take under a millisecond.
const beginPass = () => deadline = preciseTime() + 0.5;
const hasTime = () => preciseTime() < (deadline += 0.001);
let atMeeting, failure, deadline;
const other = new Thread(() => {
    for (let state; (state = Atomics.compareExchange(words, request, isRequested, hasBegun)) !== shouldEnd;) {
        if (state !== isRequested)
            continue;
        try {
            atMeeting();
        } catch (error) {
            failure ??= error;
        }
        Atomics.store(words, request, isIdle);
    }
});

function waitForOtherThread() {
    while (Atomics.load(words, request) !== isIdle) { }
    if (failure)
        throw failure;
}

function stepThrough(func, table, key, place, goesOn) {
    words[countdown] = place;
    meetBetweenInstructions(words, true, goesOn);
    const result = func(table, key);
    meetBetweenInstructions();
    waitForOtherThread();
    return result;
}
noDFG(stepThrough);

// A system call ends the stepping, and it does not wait for a thread that is late.
function repeatUntilStepped(what, countSteps) {
    beginPass();
    for (let attempt = 0; attempt < 100; ++attempt) {
        const steps = countSteps();
        if (steps >= 50 || !hasTime())
            return steps;
    }
    throw new Error(`${what}: too few steps`);
}

// The first storage has eight buckets and room for four entries, the next 32 and 16. The key is one more than those that are added.
const changes = [
    { added: 0, deleted: 0, change: "add(key)" },
    { added: 3, deleted: 0, change: "add(key)", firstKeys: [0, 10, 20, 30, 40, 50] },
    { added: 3, deleted: 0, change: "getOrInsert(key, 'new')", onlyFor: Map },
    { added: 4, deleted: 0, change: "add(key)" },
    { added: 16, deleted: 10, change: "add(key)" },
    { added: 3, deleted: 0, change: "add(key - 1)" },
    { added: 3, deleted: 0, change: "delete(key - 1)" },
    { added: 16, deleted: 12, change: "delete(key - 1)" },
    { added: 3, deleted: 0, change: "clear()" },
];

function test(Table, { added, deleted, change }, firstKey) {
    const key = firstKey + added, keys = Array.from({ length: added + 1 }, (_, i) => firstKey + i);
    const what = `${Table.name} with ${added} - ${deleted} entries from ${firstKey}, ${change}`;
    // Optimized code becomes the owner of the table, and then adds to it without the lock.
    const add = optimized("table, key", Table === Map ? "table.set(key, key);" : "table.add(key);", func => func(new Table, key));
    const make = () => {
        const table = new Table;
        keys.slice(0, added).forEach(key => add(table, key));
        keys.slice(0, deleted).forEach(key => table.delete(key));
        return table;
    };
    const write = optimized("table, key", "table." + (Table === Map ? change.replace(/add\((.*)\)/, "set($1, 'new')") : change), func => func(make(), key));
    const before = make(), after = make();
    write(after, key);
    const reads = (Table === Map ? ["get", "has"] : ["has"]).map(name =>
        optimized("table, key", `return ${Table.name}.prototype.${name}.call(table, key);`, func => keys.forEach(key => (func(before, key), func(after, key)))));
    // In a lower tier it would lock the table, and so take it from its owner.
    let size;
    atMeeting = () => size = optimized("table", "return table.size;", func => (func(new Table), func(new Table([[0, 0]]))));
    Atomics.store(words, request, isRequested);
    waitForOtherThread();

    let table, hasSeenChange;
    const check = (read, key, result) => {
        hasSeenChange ||= result !== read(before, key);
        if (hasSeenChange && result !== read(after, key))
            throw new Error(`${what}: ${String(result)} for ${key}`);
    };
    const stepThroughChange = reads => {
        const readAll = () => reads.forEach(read => keys.forEach(key => check(read, key, read(table, key))));
        let meetings = 0;
        atMeeting = () => {
            readAll();
            ++meetings;
            words[countdown] = +hasTime();
        };
        [table, hasSeenChange] = [make(), false];
        stepThrough(write, table, key, 1, true);
        hasSeenChange = true;
        readAll();
        return meetings;
    };
    repeatUntilStepped(what, () => stepThroughChange(reads));
    // This one waits for the held bit, and so misses what is behind it.
    repeatUntilStepped(what, () => stepThroughChange([size, ...reads]));

    if (firstKey)
        return;
    atMeeting = () => write(table, key);
    for (const read of reads) {
        const readWithMeetingAt = place => {
            [table, hasSeenChange] = [make(), false];
            check(read, key - 1, stepThrough(read, table, key - 1, place, false));
            return place - words[countdown];
        };
        // The time is quadratic, so a long lookup gets a sample.
        const length = repeatUntilStepped(what, () => Math.min(readWithMeetingAt(1e9), readWithMeetingAt(1e9)));
        const stride = Math.ceil(length ** 2 / 50000);
        for (let place = 1 + Math.floor(Math.random() * Math.min(stride, length)); place <= length && hasTime(); place += stride)
            readWithMeetingAt(place);
    }
}

try {
    for (const Table of [Map, Set]) {
        for (const change of changes.filter(({ onlyFor = Table }) => onlyFor === Table)) {
            // With some of them, the new entry goes in front of others.
            for (const firstKey of change.firstKeys ?? [0])
                test(Table, change, firstKey);
        }
    }
} finally {
    Atomics.store(words, request, shouldEnd);
    other.join();
}
