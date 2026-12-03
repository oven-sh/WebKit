//@ runDefault("--useJIT=0")
function depth() {
    try {
        return depth() + 1;
    } catch {
        return 0;
    }
}

$vm.setMaxStackUsage(512 * 1024);
const small = depth();
$vm.setMaxStackUsage(1024 * 1024);
const large = depth();
if (large < small * 1.8)
    throw new Error(`${small} and ${large} are too close`);
