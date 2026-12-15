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

Automata are slow where states are many (`/a[ab]{20}c/`) or move many values (`/.{1,255}@/u`), where a lookaround reads far at every
position, and where each of many matches does (`/a*b|a/g`). The table has a bit for each instruction and position: whether a thread
there is **live**, that is, can get to a match. One pass against the direction of the program computes it, 64 positions to a word,
and lookarounds first. A match then begins at the next live start and takes the preferred live branch at each split, so it reads
nothing but itself. Only the starts and the carries between blocks of 64 are kept, and a block is computed again when it is needed.
The table alone could answer everything (`useRegExpLinearAutomata`), but it has to be filled for the whole subject before it answers
once, and it serves no other subject.

The path that finds the captures of a lookaround ends where it crosses the edge of a block as an earlier one did. Those crossings may take
`regExpLinearMemoryLimit` or four bytes per character. If they do and a long path meets none, they are forgotten, and half as many edges count.

With **backreferences** the table takes a reference to match anything. The backtracker tries only live branches, and remembers where it
has failed by instruction, position and the texts of the groups that can still be referenced from there (`LinearProgram::tagsReadLater`).
That is linear for a bounded number of such texts, as in `/(["']).*?\1/`. A lookaround without a backreference never runs on the
backtracker: the table knows where it holds. Its captures are found after the match, or, if something refers to them, on the spot, and
the table remembers what it has read for that (`LinearTable::retrace()`). Only a lookaround with a backreference of its own is run again
for each attempt. Matching backreferences is NP-hard, so no engine is linear for all.

## The fallback

1. `needsBacktrackingBudget()` bounds the steps of a pattern by its shape. Where that is linear, nothing is counted.
2. Otherwise the JIT and the bytecode interpreter count steps. A match may take 256, plus 8 for each character it has got from its
   start, forward or in a lookbehind. A `test()` that the DFG or FTL inlined gets those of the first 1024 characters at once.
   Elsewhere the steps that remain are in a register, but for the code of an image on x86-64 and for code that reads surrogate pairs or
   calls out. The interpreter has a copy that does not count, for patterns that need no budget.
   Where one backtracking engine leaves a match to another, it has got as far as the further of the two.
3. A match that does not start at 0 is one of many, or a restart behind a match inside a surrogate pair. It keeps only the steps
   that it earned up to its own end (`overdraftOfMatch()`), so matches that are within budget take linear time together.
4. Over budget, the engines take turns (`LinearMatcher::takeTurns`). The linear one is credited with the steps that backtracking
   wasted. It pays as it goes for compiling, building states and reading, and keeps what it built. The table gets as much, summed
   over the matches in its subject. If that is not enough, backtracking starts over with four times the steps.
5. One of many matches passes its first turn, and is usually just made again. Once they have wasted half to twice the budget of their whole
   subject, the table answers without asking backtracking, for as long as that credit lasts. The subject is known by a
   `Weak<JSString>`. Matches in other subjects still begin on backtracking. When the table has given up a match, it saves up twice
   the steps that it lost before it begins another (`Search::stepsGivenUp`).
6. What a step takes differs between the engines, and for the interpreter between subjects. So the table is credited with twice as
   much after each turn that fills it or answers with less work than backtracking, up to 2^10 times the waste (`Search::trust`), and
   with half as much after each that does not: a path through a long lookaround can read much of the table again. A path may run into
   debt, which is paid before the next. Automata that keep failing in a subject get less and less too, but neither gets less than
   2^-6 of the waste. All this is for searches in which some match has read far (`Search::hasReadFar`). In others the table only
   finishes matches that are over budget, and gets less once hundreds of them have cost it more than backtracking.
7. Where the table falls behind like that, each match reads far but hardly repeats itself, and backtracking is the fastest. The next
   matches then begin on it with the allowance that the last one needed (`Search::allowanceToGoFirst`). The table still gets its share.
   Where backreferences have made this engine leave a subject to backtracking, they begin without a budget.
8. When backtracking reaches `Yarr::matchLimit` or runs out of memory, with a budget or without, the linear engine goes on alone.

Step 4 has a price wherever backtracking needs a few times its budget and is still the faster engine, in a single match too. It starts
over in each turn, and the next subject gets the same turns. `/(?=.*[a-z])(?=.*[A-Z])(?=.*\d).{8,}/` on a password that it rejects, or
hundreds of routes as the alternatives of one pattern, take two to three times as long as with backtracking alone. It can be five to
eight times where backtracking spends its steps in long runs such as `.*`, because those are its fastest.

Steps 3 and 5 have a price: `/foo(?=.*bar)/g` with a few matches in each long line takes up to three times as long. It can be
more where a lookahead counts to hundreds and captures, as in `/\w(?=(.{1,1000})*$)/g`, because no two matches meet in it soon.
It can be about ten times for `/(?=(.{1,500}))/g` in a short subject, and for a reference behind hundreds, as in `/(\w)(?=.{0,500}\1)/g`.
Ten matches that each read all of a subject can also have its table filled, which for a large pattern takes tens of times as long as they do.

A pattern that is hard for this engine, but backtracks little, is still answered by backtracking. When the matchers of a VM
exceed `regExpLinearMemoryLimit`, the least recently used are emptied. The table of an abandoned search goes with its subject at a
collection, or, if the search goes first, after enough matches in other subjects. A fifth search of a `RegExp` replaces the shortest.

`vm.regExpCache()->fallbackCounts()` has how many matches of the VM went over budget, how many of all this engine answered, how many
were given up with "no match", and the steps that this engine took. It always counts, so an embedder can report it from production.
`$vm.regExpLinearEngineCounts()` is for tests, which notice quadratic work in a small subject by its steps. In compiled programs,
`RegExpMatchesOverBudget` counts too.

A new way to repeat work in `YarrJIT.cpp` or `YarrFlatProgramMatcher.cpp` has to be charged for, and needs a line in
`JSTests/stress/regexp-linear-fallback-charges.js`.

## Compiled programs

They have the same budget and take the same turns. Nothing of an automaton is in the image: it is made from the source of the
pattern when a match first needs it.

- **Code in an image** counts as the JIT's does. A stub that gets any result below -1 leaves the match to its operation, which
  makes it again through `RegExp::match()`.
- **A flat program** counts in `Enclosure::charge()`. Once its turn is long enough it starts over with its table of failed searches,
  which often answers first where a DFA explodes. Code in an image gets there by handing a long search over.
  Without a budget that table tells at once where the JIT would give up. With one the match looks for its real answer first, which for
  a pattern that is not protected can take as long as on the JIT: `/^(a+)+\1$/` fails after half a second instead of a millisecond.
- **The code of a `RegExpMatchPlan`**, in place or as a matcher, counts nothing. It takes only subjects so short that its shape
  bounds its steps (`maxLengthWithoutBudget()`). Of a longer one, code in place that does not search still tests the first character.
- An image does not depend on the options of the process that builds it. With `useRegExpLinearFallback` off its code still counts,
  and a match that is over budget is made again without one. `forceRegExpLinearEngine` does not reach it.
- Which patterns need a budget depends on how the engine searches. One that searches in another way than the JIT has to say so in
  `SearchStrategy`.

In `jsc`, `--useRegExpImageMode=1` runs code as for an image, and with `--useRegExpJIT=0` it runs flat programs. It also
turns to flat programs after 64 MB of code, so a fuzzer needs a new process every few thousand patterns.

## What it does not protect

By the nature of the problem:

- Backreferences to many different texts: `/<(\w+)>.*?<\/\1>/` is quadratic in a subject of distinct tags. After 2^24 steps and 512
  per character the engine leaves the subject to backtracking, and after 2^16 and 16 per character where the work is
  not about linear and little of what it has remembered was of use (`LinearBacktracker::isOfUse()`), as here. Until then it can take a few times as long as backtracking alone.
  A pattern that allows no more than 64 texts has 2^24 and 4096 per character, however the work looks, unless a lookaround both
  captures and has a backreference. If all references ignore case, texts that differ only in the case of ASCII letters are one.
- The size of the pattern. Counted repetition is unrolled, and a character can cost a step for each instruction. Patterns of more
  than 2^18 instructions, or beyond the limits of `LinearCompiler`, are left to backtracking.
- The answer, for both of those. The last turns end after a few times `Yarr::matchLimit` steps, and then it is still "no match".
- The sum over different strings, such as the slices of a tokenizer.

By choice:

- A sticky pattern that is tried at every position. The table would serve, but every pattern of every lexer would have to count its
  steps. Off its fast path `split()` does that with any pattern: for a `RegExp` that is subclassed, frozen or has properties of its
  own, and for all of a realm that has frozen `RegExp` or its prototype, or has ever replaced `exec()` or a getter of the flags.
- Searches that alternate match by match and have no room beside each other. A `RegExp` keeps four, or only one whose table takes
  more than a quarter of `regExpLinearMemoryLimit`, and that limit is for all matchers together.
- Backreferences where one attempt loops over more than a few million characters. The stack is bounded by `maxRegExpStackSize`.
  What is remembered is bounded by half of `regExpLinearMemoryLimit`: ten million positions, divided among the texts and the loops.
  Just beyond that, a pattern with tens of texts takes up to four times as long as with backtracking alone.
- A lookahead that captures and repeats a count up to the end of a subject of megabytes. The table answers at once only after as many
  long paths as the count, and makes those on 2^-6 of the waste. `/\w(?=(.{1,16})*$)/g` takes seconds for a million characters, and
  minutes for four.
- Work that the pattern alone bounds and that is not counted: long literal text, and in machine code a fixed count in a pattern
  that has no other choice to make. `/\w{1000}=/` can read 1000 characters from each position, and `/a{50000}b/` 50000.
- `Yarr::RegularExpression` and other callers of `Yarr::interpret()`, such as the filters of Bun's bundler plugins. They would have
  to keep their source and call `takeTurns()`. They still give up at `Yarr::matchLimit`.
- An embedder that calls `RegExp::match()` without the `JSString`. Its matches share nothing, and neither do the restarts of a single
  one behind surrogate pairs: `/\B(?<!x[^]*)/u` is quadratic there.
- Patterns with `\p{...}` in an executable from which the tables of Unicode properties were removed by name.

## Options

| Option | Default | |
|---|---|---|
| `useRegExpLinearFallback` | true | |
| `forceRegExpLinearEngine` | false | No backtracking for any supported pattern, unless the engine runs out of memory or stack |
| `useRegExpLinearAutomata` | true | Off, the table answers everything |
| `verboseRegExpLinearEngine` | false | Logs the patterns that get here |
| `regExpBacktrackingAllowance` | 256 | |
| `regExpBacktrackingStepsPerCharacterLog2` | 3 | |
| `regExpLinearCacheSize` | 2 MB | For each automaton of the body, and for the blocks of a table. Divided among lookarounds |
| `regExpLinearMemoryLimit` | 32 MB | For all matchers of a VM. The one used last stays even if it is larger |
| `maxRegExpStackSize` | 192 MB | Also bounds a table, unless that takes less than two bytes per character |

`PerformanceTests/RegExpLinear` has the benchmarks, and `JSTests/stress/resources/regexp-differential.js` is the fuzzer.
