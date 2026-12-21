//@ runDefault("--regExpLinearEngineTimeShare=1", "--regExpSampleInterval=1")

// The racer remembers something for each of these texts, and backtracking is far faster. That memory is counted, and soon given back.

load("./resources/regexp-linear-counts.js", "caller relative");

const hasMuch = () => $vm.regExpLinearEngineCounts().bytesOfMatchers > 4 << 20;

for (let i = 1; !hasMuch(); ++i) {
    shouldBeWithin(i, 1, 20, "races that took little memory");
    /(\w{12}).*\1/.test(Array.from({ length: 1000 * i }, (_, i) => 10000 + i).join("_"));
    sleepSeconds(0.05);
}

for (let i = 0; hasMuch(); ++i) {
    shouldBeWithin(i, 0, 30, "tenths of a second");
    sleepSeconds(0.1);
}
