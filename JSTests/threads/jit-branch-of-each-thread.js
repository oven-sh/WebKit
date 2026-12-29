//@ slow!
//@ skip unless $isFTLPlatform and $jitTests and supportsJSThreads? and $hostOS != "windows"
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
//@ run("default", "--useFTLJIT=1", "--validateDoesGC=0")
load("./resources/harness.js", "caller relative");
load("./resources/speed.js", "caller relative");

shouldBeAsFastWhenShared("a call", () => {
    const add = (a, b) => a + b | 0, xor = (a, b) => a ^ b, sums = [0, 0];
    return (index, count) => {
        let sum = 0;
        for (let i = 0; i < count; ++i)
            sum = index ? add(sum, i) : xor(sum, i);
        sums[index] = sum;
        return $vm.ftlTrue();
    };
});
