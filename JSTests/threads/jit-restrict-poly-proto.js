//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--forcePolyProto=1")
load("./resources/harness.js", "caller relative");

// The properties move to other slots, but the prototype has to stay in the first.
new Thread(() => {
    function C() { this.a = 1; }
    const object = new C;
    Thread.restrict(object);
    for (let i = 0; i < 4; ++i) {
        fullGC();
        object["added" + i] = { };
        assert(Object.getPrototypeOf(object) === C.prototype, "lost its prototype");
    }
}).join();
