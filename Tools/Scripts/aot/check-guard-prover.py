#!/usr/bin/env python3
"""Holds aot/machine/AOTMachineGuardProver.cpp against Z3.

    check-guard-prover.py <testaot> [--seed N] [--count N] [--jobs N]

Draws random procedures and has `testaot prove-guards` judge their guards. For each guard that it calls proven,
Z3 looks for inputs that make it fail, among all values of every input and of memory, on every path that
enters no block more than TURNS times. Prints the procedure and exits with 1 if there are any. Needs `pip install z3-solver`.

The text of a procedure, which tests/machine/guards/*.ir use too. 5 is a constant of 32 bits and 5L one of 64.

    Procedure <name>                    Block <name>
    x = Any 32|64                       x = Phi 32|64                Upsilon <value> <phi>
    x = <machine opcode> <value>..      x = Load <field> <base>      Store <field> <base> <value>
    Call [<the one field it writes>]    Guard <condition>
    Jump <block>    Branch <value> <block> <block>    Switch <value> <constant> <block> <block>    Return

Fields: `type` (a byte, never written), `shape` (never written but for bit 2), `length`, `vector` (64 bits), `other` (not tracked).
"""

import argparse
import collections
import multiprocessing
import random
import subprocess
import sys
import tempfile

import z3

TURNS = 3
BATCH = 20
FIELDS = {"type": 8, "shape": 32, "length": 32, "vector": 64, "other": 32}
COMPARISONS = {
    "Equal": lambda a, b: a == b, "NotEqual": lambda a, b: a != b,
    "LessThan": lambda a, b: a < b, "LessEqual": lambda a, b: a <= b, "GreaterThan": lambda a, b: a > b, "GreaterEqual": lambda a, b: a >= b,
    "Below": z3.ULT, "BelowEqual": z3.ULE, "Above": z3.UGT, "AboveEqual": z3.UGE,
}


def amount(a, b):
    return z3.ZeroExt(a.size() - 32, b) & (a.size() - 1)


OPERATIONS = {
    "Add": lambda a, b: a + b, "Sub": lambda a, b: a - b, "Mul": lambda a, b: a * b,
    "BitAnd": lambda a, b: a & b, "BitOr": lambda a, b: a | b, "BitXor": lambda a, b: a ^ b,
    "Shl": lambda a, b: a << amount(a, b), "SShr": lambda a, b: a >> amount(a, b), "ZShr": lambda a, b: z3.LShR(a, amount(a, b)),
    "SExt32": lambda a: z3.SignExt(32, a), "ZExt32": lambda a: z3.ZeroExt(32, a), "Trunc": lambda a: z3.Extract(31, 0, a),
    "Select": lambda c, a, b: z3.If(c != 0, a, b),
}


class Writer:
    """Most guards are near misses of what a branch has tested: that is where a wrong rule shows."""

    def __init__(self, seed):
        self.random = random.Random(seed)
        self.lines = [f"Procedure p{seed}", "Block entry"]
        self.count = 0
        self.bits = {}
        self.forms = {}
        self.tested = []
        self.forks = 3
        self.loads = self.random.choice([0, 0, 0.3, 0.8])
        self.fields = self.random.sample(list(FIELDS), self.random.choice([1, 2]))
        self.cells = [self.define(64, "Any", "64") for _ in range(self.random.choice([1, 2]))]
        self.values = [self.define(bits, "Any", str(bits)) for bits in self.random.choices([32, 32, 64], k=2)]
        self.statements(self.random.randint(3, 7))
        self.guards()
        self.lines.append("Return")

    def chance(self, p):
        return self.random.random() < p

    def name(self):
        self.count += 1
        return f"n{self.count}"

    def define(self, bits, *form):
        name = self.name()
        self.lines.append(f"{name} = {' '.join(form)}")
        self.bits[name], self.forms[name] = bits, form
        return name

    def constant(self, bits, value=None):
        if value is None:
            value = self.random.choice([0, 0, 0, 0, 0, 4, 8, -8, 255, 2**31, -2**31, 2**32, 2**63]) + self.random.choice([-2, -1, -1, 0, 0, 0, 1, 2])
        text = str((value + 2**(bits - 1)) % 2**bits - 2**(bits - 1)) + ("L" if bits == 64 else "")
        self.bits[text] = bits
        return text

    def resize(self, value, bits):
        return value if self.bits[value] == bits else self.define(bits, "Trunc" if bits == 32 else self.random.choice(["SExt32", "ZExt32"]), value)

    def pick(self):
        if self.chance(self.loads):
            field = self.random.choice(self.fields)
            return self.define(max(FIELDS[field], 32), "Load", field, self.random.choice(self.cells))
        return self.random.choice(self.values[-3:] if self.chance(0.6) else self.values)

    def operand(self, bits):
        return self.constant(bits) if self.chance(0.5) else self.resize(self.pick(), bits)

    def derive(self, value):
        bits = self.bits[value]
        opcode = self.random.choice(list(OPERATIONS) + ["Add"] * 4 + ["BitAnd"])
        if opcode in ("SExt32", "ZExt32", "Trunc"):
            return self.resize(value, 96 - bits)
        if opcode in ("Shl", "SShr", "ZShr"):
            return self.define(bits, opcode, value, self.constant(32, self.random.choice([1, 1, 2, 3, 15, 30, 31, 33, 63])))
        if opcode == "Mul":
            return self.define(bits, opcode, value, self.constant(bits, self.random.choice([3, 5, -3])))
        other = self.operand(bits)
        if opcode == "Select":
            return self.define(bits, opcode, self.compare(value, other), value, other)
        return self.define(bits, opcode, value, other)

    def near(self, value):
        if value not in self.forms:
            return self.constant(self.bits[value], int(value.rstrip("L")) + self.random.choice([-1, 0, 0, 1, 4]))
        form = self.forms[value]
        if form[0] == "Load":
            again = self.define(self.bits[value], "Load", form[1], self.random.choice(self.cells))
            return self.define(32, "BitOr", again, self.random.choice("4446")) if form[1] == "shape" and self.chance(0.6) else again
        if form[0] in OPERATIONS and self.chance(0.3):
            return self.near(form[-1] if form[0] == "Select" else form[1])
        return self.derive(value) if self.chance(0.3) else value

    def compare(self, a, b):
        bits = self.random.choice([self.bits[a], self.bits[b]])
        return self.define(32, self.random.choice(list(COMPARISONS)), self.resize(a, bits), self.resize(b, bits))

    def test(self, a=None):
        a = a or self.pick()
        a = self.derive(a) if self.chance(0.25) else a
        if self.chance(0.08):
            self.tested.append((a, self.constant(self.bits[a], 0)))
            return a
        self.tested.append((a, self.operand(self.bits[a])))
        condition = self.compare(*self.tested[-1])
        return self.define(32, self.random.choice(["BitAnd", "BitOr"]), condition, self.resize(self.test(), 32)) if self.chance(0.15) else condition

    def goal(self):
        if self.tested and self.chance(0.6):
            a, b = self.random.choice(self.tested)
            if self.chance(0.05):
                return a
            goal = self.compare(self.near(a), self.near(b if self.chance(0.7) else self.random.choice(self.random.choice(self.tested))))
        else:
            a = self.pick()
            goal = self.compare(a, self.near(a) if self.chance(0.3) else self.operand(self.bits[a]))
        if self.chance(0.12):
            goal = self.define(32, self.random.choice(["BitAnd", "BitOr"]), goal, self.resize(self.goal(), 32))
        return self.define(32, "BitXor", goal, "1") if self.chance(0.1) else goal

    def guards(self):
        for _ in range(8):
            # On a side way, or it would be a fact for every later one.
            side, on = self.name(), self.name()
            self.lines += [f"Branch {self.define(32, 'Any', '32')} {side} {on}", f"Block {side}"]
            for _ in range(self.random.choice([1, 1, 2])):
                self.lines.append(f"Guard {self.goal()}")
            self.lines += ["Return", f"Block {on}"]

    def branch(self, one, other, value=None):
        if self.chance(0.1):
            value = self.pick()
            self.tested.append((value, self.constant(self.bits[value])))
            self.lines.append(f"Switch {value} {self.tested[-1][1]} {one} {other}")
        else:
            self.lines.append(f"Branch {self.test(value)} {one} {other}")

    def phis(self):
        phis = [self.name() for _ in range(self.random.choice([1, 1, 2]))]
        for phi in phis:
            self.bits[phi], self.forms[phi] = self.bits[self.random.choice(self.values)], ("Phi",)
        return phis

    def hand(self, values, phis):
        self.lines += [f"Upsilon {self.resize(value, self.bits[phi])} {phi}" for value, phi in zip(values, phis)]

    def begin(self, block, phis):
        self.lines += [f"Block {block}"] + [f"{phi} = Phi {self.bits[phi]}" for phi in phis]
        self.values = self.values + phis

    def diamond(self):
        arms, join, phis = [self.name(), self.name()], self.name(), self.phis()
        self.branch(*arms)
        values, tested = self.values[:], self.tested[:]
        for arm in arms:
            self.lines.append(f"Block {arm}")
            self.statements(self.random.randint(0, 2))
            self.hand([self.operand(self.bits[phi]) for phi in phis], phis)
            self.lines.append(f"Jump {join}")
            self.values, self.tested = values[:], tested[:]
        self.begin(join, phis)

    def loop(self):
        head, body, latch, done, phis = self.name(), self.name(), self.name(), self.name(), self.phis()
        starts = [self.operand(self.bits[phi]) for phi in phis]
        self.hand(starts, phis)
        self.lines.append(f"Jump {head}")
        self.begin(head, phis)
        self.tested += zip(phis, starts)
        tests_at_head = self.chance(0.7)
        if tests_at_head:
            self.branch(body, done, phis[0])
            self.lines.append(f"Block {body}")
        values, tested = self.values[:], self.tested[:]
        self.guards()
        self.statements(self.random.randint(0, 2))
        steps = [self.define(self.bits[phi], "Add", phi, self.constant(self.bits[phi], self.random.choice([1, 1, -1, 2, 0]))) if self.chance(0.7) else self.near(self.pick()) for phi in phis]
        if not tests_at_head:
            self.branch(latch, done, steps[0])
            self.lines.append(f"Block {latch}")
        self.hand(steps, phis)
        self.lines += [f"Jump {head}", f"Block {done}"]
        self.values, self.tested = values, tested

    def statements(self, count):
        for _ in range(count):
            kind = self.random.choice(["value", "value", "leave", "leave", "leave", "write", "guards", "diamond", "loop"])
            if kind == "value":
                self.values.append(self.derive(self.pick()))
            elif kind == "leave":
                out, on = self.name(), self.name()
                self.branch(*self.random.sample([out, on], 2))
                self.lines += [f"Block {out}", "Return", f"Block {on}"]
            elif kind == "write":
                field = self.random.choice(["length", "vector"])
                self.lines.append(self.random.choice(["Call", f"Call {field}", f"Store {field} {self.random.choice(self.cells)} {self.operand(FIELDS[field])}"]))
            elif kind == "guards":
                self.guards()
            elif self.forks:
                self.forks -= 1
                getattr(self, kind)()


def refute(lines, verdicts, totals):
    """Returns the number of a line with a proven guard that can fail."""
    program = [line.split() for line in lines]
    starts = {words[1]: index for index, words in enumerate(program) if words[0] == "Block"}
    guards = [index for index, words in enumerate(program) if words[0] == "Guard"]
    assert len(guards) == len(verdicts)
    proven = {index for index, verdict in zip(guards, verdicts) if verdict == "proven"}
    reached, undecided = set(), set()
    solver = z3.Solver()
    solver.set(timeout=2000)

    def fresh(bits):
        return z3.FreshConst(z3.BitVecSort(bits))

    def any_memory(field):
        return z3.FreshConst(z3.ArraySort(z3.BitVecSort(64), z3.BitVecSort(FIELDS[field])))

    def is_idle(index):
        while program[index][0] not in ("Return", "Jump", "Branch", "Switch") and index not in proven:
            index += 1
        return program[index][0] == "Return"

    def run(block, condition, values, handed, memory, visits):
        if visits.count(block) >= TURNS or is_idle(starts[block]):
            return None
        solver.push()
        solver.add(condition)
        found = run_block(starts[block], dict(values), dict(handed), dict(memory), visits + [block]) if solver.check() != z3.unsat else None
        solver.pop()
        return found

    def run_block(index, values, handed, memory, visits):
        def value(text):
            return values[text] if text in values else z3.BitVecVal(int(text.rstrip("L")), 64 if text.endswith("L") else 32)

        def go(block, condition=True):
            return run(block, condition, values, handed, memory, visits)

        while True:
            index += 1
            first, *rest = program[index]
            if first == "Return":
                return None
            if first == "Jump":
                return go(rest[0])
            if first in ("Branch", "Switch"):
                taken = value(rest[0]) != 0 if first == "Branch" else value(rest[0]) == value(rest[1])
                return go(rest[-2], taken) or go(rest[-1], z3.Not(taken))
            if first == "Guard":
                if index in proven:
                    reached.add(index)
                    result = solver.check(value(rest[0]) == 0)
                    if result == z3.sat:
                        return index
                    if result == z3.unknown:
                        undecided.add(index)
                solver.add(value(rest[0]) != 0)
            elif first == "Upsilon":
                handed[rest[1]] = value(rest[0])
            elif first == "Store":
                memory[rest[0]] = z3.Store(memory[rest[0]], value(rest[1]), value(rest[2]))
            elif first == "Call":
                memory.update({field: any_memory(field) for field in rest or ["length", "vector"]})
            else:
                _, opcode, *operands = rest
                if opcode == "Any":
                    result = fresh(int(operands[0]))
                elif opcode == "Phi":
                    result = handed[first]
                elif opcode == "Load":
                    field = operands[0]
                    result = fresh(32) if field == "other" else memory[field][value(operands[1])]
                    result = z3.ZeroExt(24, result) if field == "type" else result ^ (fresh(32) & 4) if field == "shape" else result
                elif opcode in COMPARISONS:
                    result = z3.If(COMPARISONS[opcode](*map(value, operands)), z3.BitVecVal(1, 32), z3.BitVecVal(0, 32))
                else:
                    result = OPERATIONS[opcode](*map(value, operands))
                values[first] = result

    found = run("entry", True, {}, {}, {field: any_memory(field) for field in FIELDS}, []) if proven else None
    totals.update(procedures=1, guards=len(guards), proven=len(proven), confirmed=len(reached - undecided - {found}), unreached=len(proven - reached), undecided=len(undecided))
    return found


def judge(testaot, procedures):
    with tempfile.NamedTemporaryFile("w", suffix=".ir") as file:
        file.write("".join(f"# {line}\n" for line in ["RUN: prove-guards", "-- code", *(line for lines in procedures for line in lines), "-- end of code"]))
        file.flush()
        output = subprocess.run([testaot, "prove-guards", file.name], stdout=subprocess.PIPE, text=True, check=True).stdout
    verdicts = collections.defaultdict(list)
    for name, _, verdict in map(str.split, output.splitlines()):
        verdicts[name].append(verdict)
    return [verdicts[lines[0].split()[1]] for lines in procedures]


def check(job):
    testaot, seeds = job
    sys.setrecursionlimit(10000)
    procedures = [Writer(seed).lines for seed in seeds]
    totals = collections.Counter()
    for lines, verdicts in zip(procedures, judge(testaot, procedures)):
        if found := refute(lines, verdicts, totals):
            lines[found] += "    <== proven, and can fail"
            return totals, "\n".join(lines)
    return totals, None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("testaot")
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--count", type=int, default=5000)
    parser.add_argument("--jobs", type=int)
    options = parser.parse_args()
    seeds = range(options.seed, options.seed + options.count)
    totals = collections.Counter()
    with multiprocessing.Pool(options.jobs) as pool:
        for counted, refuted in pool.imap_unordered(check, [(options.testaot, seeds[first:first + BATCH]) for first in range(0, len(seeds), BATCH)]):
            totals.update(counted)
            if refuted:
                print(refuted)
                return 1
    print(", ".join(f"{count} {name}" for name, count in totals.items()))
    return 0 if totals["confirmed"] else 1


if __name__ == "__main__":
    sys.exit(main())
