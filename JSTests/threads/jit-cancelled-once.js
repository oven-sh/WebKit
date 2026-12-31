//@ skip unless $jitTests and supportsJSThreads?
//@ slow!
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1")
//@ run("dfg", "--useFTLJIT=0", "-e", "globalThis.requiredTier=2")
//@ run("ftl", "--useFTLJIT=1", "-e", "globalThis.requiredTier=3") if $isFTLPlatform
load("./resources/harness.js", "caller relative");

// A thread does a short job and waits, and the structure that the job was about dies meanwhile. So does each compilation that was made for it, but only
// once: if every collection cancelled the next one too, the function would be compiled for ever and never get any faster.
const currentTier = $vm.currentTier;
const isCompiling = () => { const { JIT } = $vm.helperThreadPoolStatistics(); return JIT.running || JIT.demand; };
// Far from where the scan of the stack could find an old one.
function deep(depth, func) { return depth ? [deep(depth - 1, func)][0] : func(); }
function nextJob() { return deep(40, () => new (class { })); }
const tiers = [];
function waitBetweenJobs(tier) {
    tiers.push(tier);
    for (let looks = 0; looks < 3; looks = isCompiling() ? 0 : looks + 1)
        sleepSeconds(0.002);
    if (tier >= requiredTier - 1)
        fullGC();
}
for (const func of [deep, nextJob, waitBetweenJobs, isCompiling]) {
    noInline(func);
    noDFG(func);
}

const jobs = 100;
new Thread(function () {
    let job = nextJob(), sum = 0, turns = 2;
    for (let i = 0; i < jobs;) {
        sum = sum + (job ? 1 : 0) | 0;
        if (!--turns) {
            job = nextJob();
            waitBetweenJobs(currentTier());
            turns = ++i < 3 ? 400 : requiredTier === 2 ? 1000 : 5000;
        }
    }
}).join();
const late = tiers.slice(jobs / 2);
assert(late.every(tier => tier === requiredTier), `the tiers were ${tiers.join("")}`);
