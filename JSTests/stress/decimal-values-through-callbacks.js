//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runDefault("--usePolyvariantDevirtualization=0")
// Only in these modes: it is many compilations.
// Optimized code guesses which function with Decimals a callee calls. It calls what the program calls.

load("./resources/decimal-callbacks.js", "caller relative");

for (const f of ["add", "(a, b) => a.add(b)"]) {
    for (const [helper, call] of [[folds, "help(list, @, x)"], ["0", "list.reduce(@, x)"]]) {
        test(helper, call.replace("@", `isLate ? subtract : ${f}`), "13", "7");
        test(helper, call.replace("@", `!isLate ? ${f} : Object.is`), "13", "false");
        test(helper, `(f => { for (let i = 0; i < 2; ++i) { x = ${call.replace("@", "f")}; f = isLate ? f : subtract; } return x; })(${f})`, "10", "16");
        test(helper, `(f => { try { return ${call.replace("@", "f")}; } catch (error) { return error.name; } })(isLate ? x : ${f})`, "13", "TypeError");
    }
    test("function (list, f, x) { for (let i = 0; i < list.length; ++i) { try { x = new f(x, list[i]); } catch { x = f(x, x); } } return x; }", `help(list, ${f}, x)`, "80");
}

test("function help(list, f, x, depth) { for (let i = 0; i < list.length; ++i) x = depth ? help(list, f, x, depth - 1) : f(x, list[i]); return x; }", "help(list, add, x, isLate ? 3 : 1)", "19", "91");

// One text, and variables of its own.
test("rate => (list, x) => list.reduce((a, b) => a.add(b.multiply(rate)), x)", "help(isLate ? x : list[0])(list, x)", "13", "40");
test("0", "list.reduce((a, b, i, all) => a.add(b).add(all === list && i ? b : a), x)", "25");
test("0", "list.reduce((a, b) => a.add(list.reduce((c, d) => c.add(d), b)), x)", "22");

// It leaves in the middle.
test("0", "list.reduce((a, b, i) => isLate && i ? String(a) + i : a.add(b), x)", "13", "1112");
test("0", "list.reduce(function self(a, b, i) { if (isLate && i == 1) return self.last === self ? a : null; self.last = self; return a.add(b); }, x)", "13", "12");
test("0", "(list = list.slice()).reduce((a, b) => { if (isLate) list.length = 2; return a.add(b); }, x)", "13", "12");
test("f => { try { return f(); } catch (error) { return error.stack.split('\\n', 2).map(line => line.split('@')[0]); } }",
    "help(() => list.reduce(function named(a, b, i) { if (isLate && i) throw new Error; return a.add(b); }, x))", "13", "named,reduce");
test("0", "list.reduce((a, b, i) => { const sum = a.add(b); (x.seen ??= []).push(sum); return sum; }, (x = { }, list[0])) === x.seen[2] && x.seen.map(String)", "2,3,4");
test("function (list, f, x) { for (let i = 0; i < list.length; ++i) x = i & 1 ? new f(x, list[i]) : f(x, x); return x; }", "help(list, function (a, b) { return a.add(new.target ? a : b).add(b); }, x)", "183");

// What it starts with has passed a test, and is something else.
for (const [start, late] of [["late ?? x", "0"], ["late || x", "true"], ["typeof late === 'object' ? late : x", "null"], ["late === undefined ? x : late", "[5]"]])
    test("(a, b) => { try { return a.add(b); } catch { return String(a) + String(b); } }", `list.reduce(help, (late => ${start})(isLate ? ${late} : undefined))`, "13", `${eval(late)}111`);
