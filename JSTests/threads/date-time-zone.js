//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// A change is noticed when any thread enters its VM. It reaches those that never leave theirs, and the Dates of every heap.
function setTimeZone(name) {
    assert($vm.setHostTimeZone(name));
    new Thread(() => { }).join();
}

const zones = [["UTC", 12], ["Asia/Tokyo", 21], ["America/New_York", 7], ["Europe/Berlin", 13]];
const noon = Date.UTC(2020, 0, 1, 12);
const dates = [new Date(noon), ...inParallel(3, () => new Date(noon))];
const state = { round: -1, checks: 0 };

function check([name, hours]) {
    for (const date of [...dates, new Date(noon)])
        shouldBe(date.getHours(), hours);
    shouldBe(new Date(2020, 0, 1, hours).getTime(), noon);
    shouldBe(new Intl.DateTimeFormat().resolvedOptions().timeZone, name);
}

setTimeZone("UTC");
const threads = Array.from({ length: 3 }, () => new Thread(() => {
    const errors = [];
    zones.forEach((zone, round) => {
        while (Atomics.load(state, "round") < round)
            dates.forEach(date => date.getHours());
        try {
            check(zone);
        } catch (error) {
            errors.push(error);
        }
        Atomics.add(state, "checks", 1);
        Atomics.notify(state, "checks");
    });
    return errors;
}));

zones.forEach((zone, round) => {
    setTimeZone(zone[0]);
    Atomics.store(state, "round", round);
    for (let checks; (checks = Atomics.load(state, "checks")) < threads.length * (round + 1);)
        Atomics.wait(state, "checks", checks);
});
shouldBe(threads.flatMap(thread => thread.join()).join(), "");
check(zones.at(-1));
