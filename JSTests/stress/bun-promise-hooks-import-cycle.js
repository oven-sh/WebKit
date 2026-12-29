//@ runDefault
//@ runDefault("--useJIT=0")
// A module waits, through a function of another module, for the import() of a module that imports it.
const failed = [];
for (const way of ["await", "return", "afterAwait", "then", "catch", "finally", "inFinally", "all", "allSettled", "forAwait", "resolve"]) {
    for (const when of ["never", "always"]) {
        const realm = createGlobalObject();
        realm.way = way;
        let value;
        if (when !== "never")
            $vm.setPromiseHooks(realm.Function(""));
        realm.Function("path", "return import(path)")(callerSourceOrigin().replace(/[^/]*$/, "resources/bun-promise-hooks-import-cycle/entry.js")).then(namespace => { value = namespace.value; });
        drainMicrotasks();
        $vm.setPromiseHooks();
        if (value !== 1)
            failed.push(`${way}, ${when}`);
    }
}
if (failed.length)
    throw new Error(`did not settle: ${failed.join("; ")}`);
