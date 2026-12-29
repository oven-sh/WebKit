load("./resources/coverage-counters.js", "caller relative");

const inputs = [[null], [{ get a() { throw 1; } }], [{ get b() { throw 2; } }], [{ a: 1, b: 2, c: 3, 0: 4 }]];
for (const kind of ["var", "const"]) test(`function (o) { ${kind} { @3 a, @2 @2 b, @1 class: c } = @4 o; return [a, b, c]; }`, ...inputs);
test(`function (o) { for (let { a: i, @2 "b": j, @1 0: k } = o;;) return [i, j, k]; }`, ...inputs);
test(`function (o) { const { @3 a = @1 5, @2 b, ...rest } = o; return [a, rest]; }`, ...inputs);
test(`function (o) { const { @1 \\u{e9}, @1 a: { @1 b } } = o; }`, [{ a: {} }]);
test(`function (o) { try { throw o; } catch ({ @1 a }) {} for (const { @2 a } of [o, o]); }`, [{}]);
test(`function (o) { ({ @1 a: o.x.y, @0 b: o } = o); }`, [{}]);

// Parsed more than once
test(`function (o, a) { ({ @1 a } = o); for ({ @1 a } = o; a;); for ({ @1 a } of [o]); [{ @1 a }] = [o]; }`, [{}]);
for (const head of ["function", "function*", "async function", "async function*"]) test(`${head} ({ @1 a, @1 b }) {}`, [{}]);
for (const head of ["", "async"]) test(`${head} ({ @1 a, @1 b }) => a`, [{}]);
test(`function (o, a) { new class { b = ({ @1 a } = o); }; }`, [{}]);

// No names, or no patterns
test(`function (o) { const { @0 [@1 "a"]: a, @0 ...rest } = o; }`, [{}]);
test(`function (o, a) { ({ @1 x: { @0 a }.c } = o); return { @0 a }; }`, [{}]);
