//@ runDefault("--useDollarVM=1", "--alwaysUseShadowChicken=1", "--slowPathAllocsBetweenGCs=3")

"use strict";

var verbose = false;

load("resources/shadow-chicken-support.js", "caller relative");
initialize();

// The callee allocates its scope before it logs its prologue, so there can be a collection between the tail packet of
// the caller and the prologue packet of the callee.
(function testSameArgumentCount() {
    function callee(a) {
        let captured = { a };
        expectStack([callee, caller, testSameArgumentCount]);
        return () => captured;
    }
    function caller(a) {
        return callee(a);
    }
    for (let i = 0; i < 100; ++i)
        caller(i);
})();

(function testFewerArguments() {
    function callee() {
        let captured = { };
        expectStack([callee, caller, testFewerArguments]);
        return () => captured;
    }
    function caller(a, b, c, d, e) {
        return callee();
    }
    for (let i = 0; i < 100; ++i)
        caller(i, 1, 2, 3, 4);
})();

(function testMoreArguments() {
    function callee(a, b, c, d, e) {
        let captured = { a };
        expectStack([callee, caller, testMoreArguments]);
        return () => captured;
    }
    function caller() {
        return callee(1, 2, 3, 4, 5);
    }
    for (let i = 0; i < 100; ++i)
        caller();
})();

(function testChain() {
    function callee(a) {
        let captured = { a };
        expectStack([callee, second, first, testChain]);
        return () => captured;
    }
    function second(a) {
        let captured = { a };
        return callee((() => captured)().a);
    }
    function first(a) {
        let captured = { a };
        return second((() => captured)().a);
    }
    for (let i = 0; i < 100; ++i)
        first(i);
})();

(function testRecursion() {
    function callee(n) {
        let captured = { n };
        if (n)
            return callee((() => captured)().n - 1);
        expectStack([callee, callee, callee, testRecursion]);
    }
    for (let i = 0; i < 100; ++i)
        callee(2);
})();
