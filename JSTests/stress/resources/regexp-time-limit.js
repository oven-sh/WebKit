// For tests that take minutes when they fail, which is not always enough for the timeout of the runner. A debug build is some 20 times slower.
function shouldNotHaveTakenMinutes() {
    if ($vm.currentCPUTime() > ($vm.assertEnabled() ? 200 : 30))
        throw new Error(`took ${$vm.currentCPUTime()} seconds`);
}
