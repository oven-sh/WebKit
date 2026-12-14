# The non-backtracking engine

Yarr backtracks, so a subject can make a match take polynomial or exponential time (ReDoS). `Yarr::matchLimit` ends only the
searches that repeat a group, and it ends them with "no match", right or not. This engine finds the same match and captures in
time linear in the subject. A search still begins on the backtracking engines, and comes here when it overruns a budget.

## The engine

| File | What it does |
|---|---|
| `YarrLinearPattern` | Yarr's unoptimized parse tree to prioritized NFAs, over an alphabet of character classes |
| `YarrLinearAutomaton` | A tagged DFA for one NFA, built lazily in a bounded cache, and its interpreter |
| `YarrLinearTable` | For one subject, which instructions lead to a match from which positions |
| `YarrLinearBacktracker` | Backreferences, on top of the table |
| `YarrLinearMatcher` | All that for one `RegExp`, the turns, and the account of work |

The engine generates no machine code. Which states exist is up to the subject, and the subjects that get here are often hostile.

### Automata

A **state** is the list of threads of a Pike VM, in the order backtracking would try them. For each capture bound (tag) a thread
holds where the value is, not the value. A transition carries the moves that keep that true, so one forward pass finds the start
and the end, and a second from that start the captures. A transition is built knowing the characters on both sides, so `^`, `$`, `\b`
and lookarounds of one character cost nothing when it is taken. Any other lookaround is a query on the transition, which runs the
body's own automaton, and its captures are found after the match. A full cache is cleared.

ECMAScript rejects an optional iteration that is empty, and clears captures at each iteration. The first takes one bit per thread
(Barrière and Pit-Claudel, "Linear Matching of JavaScript Regular Expressions", PLDI 2024).

### The table

Automata are slow where states are many (`/a[ab]{20}c/`) or move many values (`/\w{1,255}@/`), where a lookaround reads far at every
position, and where each of many matches does (`/a*b|a/g`). The table has a bit for each instruction and position: whether a thread
there is **live**, that is, can get to a match. One pass against the direction of the program computes it, 64 positions to a word,
and lookarounds first. A match then begins at the next live start and takes the preferred live branch at each split, so it reads
nothing but itself. Only the starts and the carries between blocks of 64 are kept, and a block is computed again when it is needed.

With **backreferences** the table takes a reference to match anything. The backtracker tries only live branches, and remembers where it
has failed by instruction, position and the texts of the referenced groups. That is linear for a bounded number of such texts, as in
`/(["']).*?\1/`. Matching backreferences is NP-hard, so no engine is linear for all.

## The fallback

1. `needsBacktrackingBudget()` bounds the steps of a pattern by its shape. Where that is linear, nothing is counted.
2. Otherwise the JIT and the bytecode interpreter count steps. A match may take 256, plus 8 for each character it has got from its
   start, forward or in a lookbehind. A `test()` that the DFG or FTL inlined gets those of up to 1024 characters at once.
3. A match that does not start at 0 is one of many, or a restart behind a match inside a surrogate pair. It keeps only the steps
   that it earned up to its own end (`overdraftOfMatch()`), so matches that are within budget take linear time together.
4. Over budget, the engines take turns (`LinearMatcher::takeTurns`). The linear one is credited with the steps that backtracking
   wasted. It pays as it goes for compiling, building states and reading, and keeps what it built. The table gets as much, summed
   over the matches in its subject. If that is not enough, backtracking starts over with four times the steps.
5. One of many matches passes its first turn, and is usually just made again. Once they have wasted twice the budget of their whole
   subject, the table answers without asking backtracking, for as long as that credit lasts. The subject is known by a
   `Weak<JSString>`. Matches in other subjects still begin on backtracking.
6. When backtracking reaches `Yarr::matchLimit` or runs out of memory, with a budget or without, the linear engine goes on alone.

Steps 3 and 5 have a price: `/foo(?=.*bar)/g` with a few matches in each long line takes up to three times as long.

A pattern that is hard for this engine, but backtracks little, is still answered by backtracking. When the matchers of a VM
exceed `regExpLinearMemoryLimit`, the least recently used are emptied. The table of an abandoned search can stay until then.

A new way to repeat work in `YarrJIT.cpp` or `YarrFlatProgramMatcher.cpp` has to be charged for, and needs a line in
`JSTests/stress/regexp-linear-fallback.js`.

## Compiled programs

They have the same budget and take the same turns. Nothing of an automaton is in the image: it is made from the source of the
pattern when a match first needs it.

- **Code in an image** counts as the JIT's does. A stub that gets any result below -1 leaves the match to its operation, which
  makes it again through `RegExp::match()`.
- **A flat program** counts in `Enclosure::charge()`. Once its turn is long enough it starts over with its table of failed searches,
  which often answers first where a DFA explodes. Code in an image gets there by handing a long search over.
- **The code of a `RegExpMatchPlan`**, in place or as a matcher, counts nothing. It takes only subjects so short that its shape
  bounds its steps (`maxLengthWithoutBudget()`).
- An image does not depend on the options of the process that builds it. With `useRegExpLinearFallback` off its code still counts,
  and a match that is over budget is made again without one. `forceRegExpLinearEngine` does not reach it.
- Which patterns need a budget depends on how the engine searches. One that searches in another way than the JIT has to say so in
  `SearchStrategy`.

In `jsc`, `--useRegExpImageMode=1` runs code as for an image, and with `--useRegExpJIT=0` it runs flat programs. It also
turns to flat programs after 64 MB of code, so a fuzzer needs a new process every few thousand patterns.

## What it does not protect

By the nature of the problem:

- Backreferences to many different texts: `/<(\w+)>.*?<\/\1>/` is quadratic in a subject of distinct tags. After 512 steps per
  character the engine leaves the subject to backtracking. In all that can take three times as long as backtracking alone.
- The size of the pattern. Counted repetition is unrolled, and a character can cost a step for each instruction. Patterns of more
  than 2^18 instructions, or beyond the limits of `LinearCompiler`, are left to backtracking.
- The answer, for both of those. The last turns end after a few times `Yarr::matchLimit` steps, and then it is still "no match".
- The sum over different strings, such as the slices of a tokenizer.

By choice:

- A sticky pattern that is tried at every position, which `split()` does too with a `RegExp` that is subclassed or has properties of
  its own. The table would serve, but every pattern of every lexer would have to count its steps.
- Backreferences where one attempt loops over more than a few million characters. The stack is bounded by `maxRegExpStackSize`.
- Work that the pattern alone bounds and that is not counted: long literal text, and in machine code a fixed count in a pattern
  that has no other choice to make. `/\w{1000}=/` can read 1000 characters from each position.
- `Yarr::RegularExpression` and other callers of `Yarr::interpret()`, such as the filters of Bun's bundler plugins. They would have
  to keep their source and call `takeTurns()`. They still give up at `Yarr::matchLimit`.
- Patterns with `\p{...}` in an executable from which the tables of Unicode properties were removed by name.

## Options

| Option | Default | |
|---|---|---|
| `useRegExpLinearFallback` | true | |
| `forceRegExpLinearEngine` | false | No backtracking for any supported pattern |
| `useRegExpLinearAutomata` | true | Off, the table answers everything |
| `verboseRegExpLinearEngine` | false | Logs the patterns that get here |
| `regExpBacktrackingAllowance` | 256 | |
| `regExpBacktrackingStepsPerCharacterLog2` | 3 | |
| `regExpLinearCacheSize` | 2 MB | For each automaton of the body, and for the blocks of a table. Divided among lookarounds |
| `regExpLinearMemoryLimit` | 32 MB | For all matchers of a VM. The one used last stays even if it is larger |
| `maxRegExpStackSize` | 192 MB | Also bounds a table, unless that takes less than two bytes per character |

`PerformanceTests/RegExpLinear` has the benchmarks, and `JSTests/stress/resources/regexp-differential.js` is the fuzzer.
