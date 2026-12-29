load("./resources/coverage-counters.js", "caller relative");

// && || ?? ?:
test(`function (a, b) { return a && @2 b; }`, [0, 0], [1, 0], [1, 1]);
test(`function (a, b) { return a || @1 b; }`, [0, 0], [1, 0], [1, 1]);
test(`function (a, b) { return a ?? @2 b; }`, [0, 0], [null, 0], [undefined, 1]);
test(`function (a, b) { a && @1 b(); a || @1 b(); a ?? @0 b(); }`, [0, () => {}], [1, () => {}]);
test(`function (a, b, c) { @!2 if (@4 a && @2 b || @3 c) @2 return 1; }`, [0, 0, 0], [0, 0, 1], [1, 0, 0], [1, 1, 0]);
test(`function (a, b, c) { @!2 if (a || @3 b && @2 c) @2 return 1; }`, [1, 0, 0], [0, 0, 0], [0, 1, 0], [0, 1, 1]);
test(`function (a, b) { @!1 if (!(@2 a && @1 b)) @1 return 1; }`, [0, 0], [1, 1]);
test(`function (a, b) { @!2 if (a ?? @2 b) @2 return 1; }`, [0, 0], [1, 0], [null, 0], [null, 1]);
test(`function (a, b) { return @3 a?.b ?? @2 b; }`, [null, 0], [{}, 0], [{ b: 1 }, 0]);
test(`function (a, b) { return a && @1 b + 1 < 3; }`, [0, 0], [1, 1]);
test(`function (a, b) { return a && @1 typeof undeclared; }`, [0], [1]);
test(`function (a) { return a ? @1 1 : @2 2; }`, [0], [1], [""]);
test(`function (a, b) { return @3 a && @2 b ? @1 1 : @2 2; }`, [0, 0], [1, 0], [1, 1]);
test(`function (a, b, c) { @!1 if (a ? @1 b : @1 c) @1 return 1; }`, [0, 0, 0], [1, 1, 0]);
test(`function (a, b) { return a && @1 (@1 (@1 -b)); }`, [0, 0], [1, 0]);
test(`function (a, b) { return 1 + (@2 a || b); }`, [0, 0], [1, 0]);
test(`function () { return [0 && @0 1, 1 && @1 1, null ?? @1 1]; }`, []);
test(`function (a) { "use strict"; return a && @1 a(); }`, [null], [() => 1]);
test(`function f(a) { "use strict"; return a ? @100000 f(a - 1) : @1 0; }`, [1e5]);

// &&= ||= ??=
test(`function (a) { a &&= @1 2; return a; }`, [0], [1]);
test(`function (a) { (() => a); a ||= @1 2; return a; }`, [0], [1]);
test(`function (b) { const a = { b }; a.b ??= @1 2; a["c"] ??= @2 3; return a; }`, [null], [1]);
test(`function (b) { const a = b; a &&= @1 2; }`, [0], [1]);

// Wherever else an AssignmentExpression is.
test(`function () { return [@1 1,@1 2,@1 null,@1 .5]; }`, []);
test(`function (a) { return [@1 a,@1 2,@1 null,@1 .5]; }`, [1]);
test(`function (a) { return [@1 1, @1 "b", @1 a, ...@1 [a]]; }`, [1]);
test(`function (a) { return { a: @1 a, [@1 a]: @1 1, ...@1 a, __proto__: @1 null }; }`, [1]);
test(`function () { let a = ""; try { ({ [{ toString() { @1 a += "key"; } }]: @1 b }); } catch { return a; } let b; }`, []);
for (const value of [`1`, `a`, `a()`, `function f() {}`, `function () {}`]) test(`function (a) { ({ [a]: @0 ${value} }); }`, [{ toString() { throw 1; } }], [{ __proto__: null }]);
test(`function (a) { return a(@1 1, ...@1 [2]) + new a(@1 1); }`, [Number]);
test(`function (a) { return a?.[@1 0]; }`, [null], [[1]]);
test(`function (a) { return a?.(@1 0); }`, [null], [Number]);
test(`function (a) { return \`\${@1 a}\${@1 a}\`; }`, [1]);
test(`function (a) { return a[@1 a = @1 0]; }`, [[1]]);
test(`function (a) { return a + (@1 a = 2); }`, [1]);
test(`function (a) { return Math.max.apply(@1 null, @1 arguments) + Math.max.apply(null, @1 [a]) + Math.max.call(@1 null, @1 a); }`, [1]);
test(`function () { return [Math.max.apply(null, [@1 1, @1 2]), Reflect.construct(@1 Array, [@1 1, @1 2], @1 Array, @1 3)]; }`, []);
test(`function (a) { return eval(@1 "a"); }`, [1]);
test(`function (a) { class A { #b; static c = a && @1 #b in a; } return A.c; }`, [{}]);
test(`function (a) { const b = () => @2 a\`\${@2 1}\`; return b() === b(); }`, [(a) => a]);
for (const operation of [`a[@1 "b"]++`, `++a[@1 0]`, `a[@1 "b"] += 1`, `a[@1 "b"] ??= 1`]) test(`function (a) { ${operation}; }`, [null]);
test(`function (a) { return 1 + @0 a; }`, [1]);

// A reference stays one.
test(`function (a) { return [(@0 a.b)(), (@0 a?.b)(), (@0 a["b"])\`\`, (@0 eval)("a.c"), typeof (@0 undeclared)]; }`, [{ b() { return this.c; }, c: 1 }]);
test(`function (a) { try { return (0, @1 a.b)(); } catch { return "no this"; } }`, [{ b() { "use strict"; return this.c; }, c: 1 }]);
test(`function (a, b = { c: 1 }) { (@0 a) = 1; (@0 a)++; [(@0 b.d)] = [a]; delete (@0 b.c); for (@0 b.e of [a]); for (@0 a in b); return [a, b]; }`, []);
test(`function (a) { (@0 a()) = 1; }`, [Object]);

// What is parsed twice.
test(`function (a) { for (@1 [a] = [1]; false;); for ([a = @1 2] of [[]]); for ((@1 a || 0).b of [1]); return a; }`, [0]);
test(`function (a) { @1 [a = @1 class { static { @1 a; } }] = []; @1 (class { static { @1 } }), @1 a; return ((b = @1 class { static { @1 } }) => @1 b.name)(); }`, []);
test(`function (async) { @1 async; @1 async (@1 1); return (@1 async => @1 async)(1); }`, [Number]);

// Default values.
test(`function (a = @1 1) { @2 return a; }`, [], [2]);
test(`function (a, b = @1 a()) { @0 }`, [null]);
test(`function ({ a = @1 1 }, [b = @1 2]) { return a + b; }`, [{}, [1]], [{ a: 1 }, []]);
test(`function (c) { let a, b; ({ a = @1 1 } = c); [b = @2 2] = []; return a + b; }`, [{}], [{ a: 1 }]);
test(`function (a, b) { ({ a = @1 a } = b); return a; }`, [1, {}], [1, { a: 2 }]);
test(`function (a, b) { [a, b] = @1 [b, a]; return [a, b]; }`, [1, 2]);
test(`(a = @1 1) => @2 a`, [], [2]);
