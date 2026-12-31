//@ requireOptions("--useJSThreads=1", "--forcePolyProto=1")
load("./resources/harness.js", "caller relative");

// The slots of private fields and of a prototype stay where they are.
class Holder {
    #field = [1];
    own = [2];
    describe() { return `${this.#field},${this.own},${Object.keys(this)}`; }
}
function Plain() { this.own = [2]; }
Plain.prototype.describe = function () { return `1,${this.own},${Object.keys(this)}`; };

new Thread(() => {
    const objects = [new Holder, new Plain];
    for (const object of objects)
        Thread.restrict(Object.defineProperty(object, "last", { get: () => 3, enumerable: true }));
    for (let i = 0; i < 3; ++i)
        fullGC();
    for (const object of objects) {
        shouldBe(object.describe(), "1,2,own,last");
        shouldBe(object.last, 3);
    }
}).join();
