load("./resources/coverage-counters.js", "caller relative");

test(`function () { const a = @1 () => @0 1, b = @1 function () { }, c = @1 class { }, d = @1 (@1 () => { }); return [a.name, b.name, c.name, d.name]; }`, []);
test(`function () { return (() => @1 ({ a: 1 }))(); }`, []);
test(`function () { function* a() @1 { @1 yield 1; @0 yield 2; } a(); return a().next(); }`, []);
test(`function () { async function* a() @1 { @1 yield 1; @0 yield 2; } a(); a().next(); }`, []);
test(`async function () @1 { }`, []);
test(`async function (a) @2 { @2 await a; @1 return 1; }`, [1], [{ then() {} }]);
test(`async (a) => @1 await a`, [1]);
test(`async (a) => @1 a`, [1]);
test(`function* (a = @1 1) @0 { }`, []);
test(`function () { class A { a = @2 1; b = @2 (2); c = @2 (3, 4); #d = @2 5; ["e"] = @2 6; static f = @1 7; static { @1 this.g = 8; } } new A; return [new A, { ...A }]; }`, []);
test(`function () { class A { a = @1 () => @0 1; b = @1 (this.a || @0 2) && @1 3; } return new A().a.name; }`, []);
test(`function () { class A { constructor() @2 { } a() @1 { } get b() @1 { } set b(c) @0 { } static c() @0 { } #d() @0 { } } class B extends A { } new B; const a = new A; a.a(); a.b; }`, []);
test(`function () { @1 class A extends Object { constructor() @1 { @1 try { super(); return; } catch @0 { } } } new A; }`, []);
test(`function () { function inlined(a) @6 { return a ? @3 1 : @3 2; } let sum = 0; for (let i = 0; i < 6; i++) sum += inlined(i & 1); return sum; }`, []);
test(`function f(a) @4 { if (a) @3 @!1 f(a - 1); @4 return a; }`, [3]);
test(`function () { const [a, b] = @1 [1, 2], { c } = @1 { c: 3 }; return a + b + c; }`, []);
