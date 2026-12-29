load("./tiers.js", "caller relative");

// Calls the first function on this thread and each other on a Thread, over and over, with the number of the call and that of the thread.
// They return whether they are in the required tier. All go on until each has run `count` times there.
function raceOptimized(count, ...steps) {
    const race = { unfinished: steps.length, failed: false };
    const deadline = preciseTime() + 120;
    const run = thread => {
        try {
            for (let i = 0, left = count; (i & 15) || (Atomics.load(race, "unfinished") && !race.failed); ++i) {
                if (steps[thread](i, thread) && !--left)
                    Atomics.sub(race, "unfinished", 1);
                if (!(i & 1023) && left > 0)
                    assert(preciseTime() < deadline, `thread ${thread} has not stayed in the ${tierNames[requiredTier]}: ${steps[thread]}`);
            }
        } catch (error) {
            race.failed = true;
            throw error;
        }
    };
    steps.forEach(step => noInline(step));
    const threads = steps.slice(1).map((_, index) => new Thread(() => run(index + 1)));
    run(0);
    threads.forEach(thread => thread.join());
}

function runOptimized(step) {
    raceOptimized(200, step, step, step);
}
