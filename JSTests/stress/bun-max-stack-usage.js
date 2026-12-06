//@ runDefault("--useJIT=0", "--disableOptionsFreezingForTesting")
function depth() {
    try {
        return depth() + 1;
    } catch {
        return 0;
    }
}

for (const byOption of [true, false]) {
    $vm.setMaxStackUsage(512 * 1024, byOption);
    const small = depth();
    $vm.setMaxStackUsage(1024 * 1024, byOption);
    const large = depth();
    if (large < small * 1.8)
        throw new Error(`${small} and ${large} are too close`);
}
