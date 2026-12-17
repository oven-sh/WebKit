//@ runDefault("--useDollarVM=1", "--alwaysUseShadowChicken=1")
//@ run("full-log", "--useDollarVM=1", "--alwaysUseShadowChicken=1", "--shadowChickenLogSize=1")

"use strict";

var verbose = false;

load("resources/shadow-chicken-support.js", "caller relative");
initialize();

// A native function logs no prologue. Its caller's tail packet must not survive a collection, or the next function that
// is called would be taken for the callee.
(function test() {
    function collectInTailPosition() {
        return gc();
    }
    function next() {
        expectStack([next, test]);
    }
    for (let i = 0; i < 10; ++i) {
        collectInTailPosition();
        next();
    }
})();

(function testDeeper() {
    function collectInTailPosition() {
        return gc();
    }
    function next() {
        expectStack([next, inner, testDeeper]);
    }
    function inner() {
        next();
        return 1;
    }
    for (let i = 0; i < 10; ++i) {
        collectInTailPosition();
        inner();
    }
})();
