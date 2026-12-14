// For tests that take minutes when they fail, which is not always enough for the timeout of the runner. There is room for a debug build.
function shouldNotHaveTakenMinutes() {
    if ($vm.currentCPUTime() > 30)
        throw new Error(`took ${$vm.currentCPUTime()} seconds`);
}
