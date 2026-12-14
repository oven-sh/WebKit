# The non-backtracking engine

Yarr backtracks, so a subject can make a match take polynomial or exponential time (ReDoS). `Yarr::matchLimit` ends only the
searches that repeat a group, and it ends them with "no match", right or not. This engine finds the same match and captures in
time linear in the subject. Every match still begins on the backtracking engines, and comes here when it overruns a budget.

## The engine

| File | What it does |
|---|---|
| `YarrLinearPattern` | Yarr's unoptimized parse tree to prioritized NFAs, over an alphabet of character classes |
| `YarrLinearAutomaton` | A tagged DFA for one NFA, built lazily in a bounded cache, and its interpreter |
| `YarrLinearJIT` | Machine code for a hot automaton (x86-64, ARM64) |
| `YarrLinearMatcher` | The automata of one `RegExp`, lookarounds, and the account of work |

A **state** is the list of threads of a Pike VM, in the order backtracking would try them. For each capture bound (tag) a thread
holds where the value is, not the value. A transition carries the moves that keep that true, so one forward pass finds the start,
the end and the captures. A transition is built knowing the characters on both sides, so `^`, `$`, `\b` and lookarounds of one
character cost nothing when it is taken. A full cache is cleared: at worst each character costs one step of the Pike VM.

ECMAScript rejects an optional iteration that is empty, and clears captures at each iteration. The first takes one bit per thread
(Barrière and Pit-Claudel, "Linear Matching of JavaScript Regular Expressions", PLDI 2024).

States also differ by which tags are equal, so `/(.*),(.*),(.*),...x/` has few states without its captures and exponentially many with
them, each of threads times tags words. An automaton with captures that fills its cache is therefore set aside. The one without finds
the bounds, and `retrace()` backtracks through the match alone, taking each branch once per position. If that needs more than half
the credit, or more memory than `maxRegExpStackSize` (a `.*` over 8 million characters), the automaton does it after all.

Any other **lookaround** is a query on the transition. It is answered by running the body's own automaton, until that has read
twice the subject. Then one pass of the reversed body answers it for all positions. Its captures are found after the match.

The **JIT** makes a block of each state, ordered by the interpreter's counts. A state that mostly loops, and a state that waits for
a match to begin, skip 16 characters at a time. At a transition that was not compiled the match starts over in the interpreter.

## The fallback

1. `needsBacktrackingBudget()` bounds the steps of a pattern by its shape. Where that is linear, nothing is counted.
2. Otherwise the JIT and the bytecode interpreter count steps, in a `test()` that the DFG or FTL inlined too. A match may take
   256 steps, plus 8 for each character it has got from its start, forward or in a lookbehind. By the length of the subject instead,
   each of the many matches of a global search could spend the budget of the whole.
3. Over budget, the engines take turns (`RegExp::matchWithBothEngines`). The linear one is credited with the steps that
   backtracking wasted. It pays for compiling, building states and lookarounds, and keeps what it built. If that is not enough,
   backtracking starts over with four times the steps. Reading is paid for afterwards, since backtracking may skip what an automaton
   reads. Of that debt a later match owes no more than the length of its own subject.
4. With the `u` or `v` flag, backtracking starts over with a new budget behind a match that begins inside a surrogate pair. After 16
   such restarts, and whenever their number has doubled, the linear engine gets a turn if the pattern needs a budget.

So a pattern whose DFA explodes, but which backtracks little, is still answered by backtracking. No subject changes the engine on
which later matches begin. When the matchers of a VM exceed `regExpLinearMemoryLimit`, the least recently used are emptied.

A new way to repeat work in `YarrJIT.cpp` or `YarrFlatProgramMatcher.cpp` has to be charged for, and needs a line in
`JSTests/stress/regexp-linear-fallback.js`.

## Compiled programs

They have the same budget and take the same turns. They have no JIT, so automata are interpreted. Nothing of an automaton is in the
image: it is made from the source of the pattern when a match first needs it.

- **Code in an image** counts as the JIT's does. A stub that gets any result below -1 leaves the match to its operation, which
  makes it again through `RegExp::match()`.
- **A flat program** counts in `Enclosure::charge()`. Once its turn is long enough it starts over with its table of failed searches,
  which often answers first where a DFA explodes. Code in an image gets there by handing a long search over.
- An image does not depend on the options of the process that builds it. With `useRegExpLinearFallback` off its code still counts,
  and a match that is over budget is made again without one. `forceRegExpLinearEngine` does not reach it.
- Which patterns need a budget depends on how the engine searches. One that searches in another way than the JIT has to say so in
  `SearchStrategy`.

In `jsc`, `--useRegExpImageMode=1` runs code as for an image, and with `--useRegExpJIT=0` it runs flat programs. It also
turns to flat programs after 64 MB of code, so a fuzzer needs a new process every few thousand patterns.

## What it does not protect

- Patterns with backreferences, of more than 2^18 instructions, or beyond the limits of `LinearCompiler`. They run as before.
- Patterns with `\p{...}` in an executable from which the tables of Unicode properties were removed by name.
- `Yarr::RegularExpression` and other callers of `Yarr::interpret()`, such as the filters of Bun's bundler plugins. They still give
  up at `Yarr::matchLimit`.
- A fixed count of one character or class is not counted: `/\w{1000,}=/` can read 1000 characters from each position.
- The sum over many matches. `/a*b|a/g` reads to the end of `aaa...` for each match, which is quadratic in either engine.
  So is trying a sticky pattern at every position. Two such sums take longer than with backtracking alone:
  - `/(\w+\s?)+:|\w+/g` would be given up at its first match. Now each match spends its budget on the rest of the subject.
  - `/\s(?![^<]*>)/g` is quadratic within a tag. If that costs less than two passes over the subject, the engines take turns in vain.
- Patterns that are hard for both engines. Where the DFA explodes, a character can cost the size of the unrolled pattern, and the
  turns of backtracking multiply that: `/(?:.{0,50},){4}x/` can take seconds for 100 KB.
- The answer, for those patterns. When backtracking reaches `Yarr::matchLimit` or runs out of memory, the linear engine has one last
  turn of a fixed length, and then the answer is still "no match". That takes a few times as long as backtracking alone. It needs
  a huge NFA, as in `/(?:a+){5000}b/`, or a long subject: a few megabytes for `/(?:a|b)*a[ab]{20}c/`.

## Options

| Option | Default | |
|---|---|---|
| `useRegExpLinearFallback` | true | |
| `forceRegExpLinearEngine` | false | No backtracking for any supported pattern |
| `verboseRegExpLinearEngine` | false | Logs the patterns that get here |
| `regExpBacktrackingAllowance` | 256 | |
| `regExpBacktrackingStepsPerCharacterLog2` | 3 | |
| `regExpLinearCacheSize` | 2 MB | For each search automaton (with and without captures). Divided among lookarounds |
| `regExpLinearMemoryLimit` | 32 MB | For all matchers of a VM. The one used last stays even if it is larger |
| `thresholdForRegExpLinearJIT` | 32768 | Characters |

`PerformanceTests/RegExpLinear` has the benchmarks, and `JSTests/stress/resources/regexp-differential.js` is the fuzzer.
