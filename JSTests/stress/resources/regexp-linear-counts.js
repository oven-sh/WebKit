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

// What happens to one subject depends on the machine and its load, so these try longer ones.
function shouldCountAtSomeScale(name, what, action, leastCount = () => 1) {
    for (let scale = 1; countsOf(() => action(scale))[name] < leastCount(scale); scale *= 2) {
        if (scale === 256)
            throw new Error(`${String(what).slice(0, 80)} was not ${name}`);
    }
}
const shouldBeRaced = shouldCountAtSomeScale.bind(null, "raced");
const shouldBeAnswered = shouldCountAtSomeScale.bind(null, "answeredByLinearEngine");
