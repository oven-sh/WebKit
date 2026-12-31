load("./tiers.js", "caller relative");

// Takes whether a run was in the required tier, and says if that was the last of `count`, which is scaled down with testLoopCount.
function countRunsInTier(count, what) {
    const deadline = preciseTime() + 60;
    let left = Math.ceil(count * Math.min(1, testLoopCount / 10000)), misses = 0;
    return isInTier => {
        if (!isInTier && left > 0 && !(++misses & 255))
            assert(preciseTime() < deadline, `has not stayed in the ${tierNames[requiredTier]}: ${what}`);
        return isInTier && !--left;
    };
}

// Calls the first function on this thread and each other on a Thread, over and over, with the number of the call and that of the thread.
// They return whether they are in the required tier. All go on until each has run `count` times there.
function raceOptimized(count, ...steps) {
    const race = { unfinished: steps.length, failed: false };
    const run = thread => {
        const isLast = countRunsInTier(count, steps[thread]);
        try {
            for (let i = 0; (i & 15) || (Atomics.load(race, "unfinished") && !race.failed); ++i) {
                if (isLast(steps[thread](i, thread)))
                    Atomics.sub(race, "unfinished", 1);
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
