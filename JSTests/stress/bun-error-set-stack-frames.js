function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${actual}, expected ${expected}`);
}
function other(error) { $vm.setStackFramesOfError(error); return error; }
function materialized() { const error = new Error; error.stack; return error; }

shouldBe(other(materialized()).stack.includes("other"), true);
for (const lock of [
    Object.freeze,
    Object.preventExtensions,
    $vm.makePropertiesImmutable,
    error => Object.defineProperty(error, "line", { configurable: false }),
    error => Object.defineProperty(error, "stack", { writable: false }),
]) {
    const error = lock(materialized());
    const before = JSON.stringify(Object.getOwnPropertyDescriptors(error));
    shouldBe(JSON.stringify(Object.getOwnPropertyDescriptors(other(error))), before);
}
