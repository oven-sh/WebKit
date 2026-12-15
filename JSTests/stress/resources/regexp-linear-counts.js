// With --useRegExpLinearEngineClock=0 these are the same in every run.
function countsOf(action) {
    const before = $vm.regExpLinearEngineCounts();
    action();
    const counts = $vm.regExpLinearEngineCounts();
    for (const name in counts)
        counts[name] -= before[name];
    return counts;
}

function shouldBeWithin(actual, least, most, what) {
    if (!(actual >= least && actual <= most))
        throw new Error(`${what}: expected ${least} to ${most} but got ${actual}`);
}
