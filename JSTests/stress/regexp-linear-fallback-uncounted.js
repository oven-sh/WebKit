//@ skip if not $jitTests
//@ runDefault("--regExpStepsPerSliceForTesting=1")
//@ run("image", "--regExpStepsPerSliceForTesting=1", "--useRegExpImageMode=1")

// The JIT counts no steps where it can tell that a search takes linear time.

const subject = "foo: 12.5, 'aaaa' <bbbb> cccc=dddd \n".repeat(100);
const keys = Array.from({ length: 600 }, (_, i) => `^\\w*key${i}=!`).join("|");
for (const regExp of [
    /\w+/, /\s+,?/, /^\s*\w+!/, /^(\w+):\s+(\S+)\s*!/, /^.*!/, /^(?=.*\d)(?=.*?<).*!/, /^foo: .+!/m, /'[^']*'!/, /<[a-z]+?>!/, /\b\w+=!/, /[ ,](\d+)\.(\d*)!/,
    /(?:^|\s)[a-z]\w*!/, /=(?=\w*!)/, /(?<=!\w*=)/, /\w{0,20}\s?!/, /(?:foo|a+)?/, /[^!]{200}!/,
    // However many such alternatives there are.
    new RegExp(keys), new RegExp(`(${keys})`),
    // The code of an image reads these runs once, and does not go back into this loop.
    ...jscOptions().useRegExpImageMode ? [/\w+>\S/, /\s*<.*>\S/, /(c+)([=d]+)d\s\S/, /^(?:[^!\\]|\\.)*$/] : [],
]) {
    const before = $vm.regExpLinearEngineCounts().overBudget;
    regExp.exec(subject);
    regExp.test(subject);
    if (jscOptions().useRegExpJIT && $vm.regExpLinearEngineCounts().overBudget !== before)
        throw new Error(`${regExp} polled`);
}

// To tell, it recurses over the groups.
for (let depth = 500; depth < 30000; depth += depth >> 2) {
    let matches = true;
    try {
        matches = new RegExp(`${"(".repeat(depth)}a*[cd]${")".repeat(depth)}`).test("ac");
    } catch (error) {
        if (!(error instanceof SyntaxError || error instanceof RangeError))
            throw error;
    }
    if (!matches)
        throw new Error(`did not match at a depth of ${depth}`);
}
