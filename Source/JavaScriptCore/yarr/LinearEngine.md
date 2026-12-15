# The non-backtracking engine

Yarr backtracks, so a subject can make a match take polynomial or exponential time (ReDoS). `Yarr::matchLimit` ends only the
searches that repeat a group, and it ends them with "no match", right or not. This engine finds the same match and captures,
and without backreferences it takes time linear in the subject.

A match still begins on a backtracking engine. One that takes long gives this engine 2% of its time, and whichever finishes first
answers. So little is lost where backtracking is the faster, and an attack usually takes fifty times what this engine needs for it, or more.

## The engine

| File | What it does |
|---|---|
| `YarrLinearPattern` | Yarr's unoptimized parse tree to prioritized NFAs, over an alphabet of character classes |
| `YarrLinearAutomaton` | A tagged DFA for one NFA, built lazily in a bounded cache, and its interpreter |
| `YarrLinearTable` | For one subject, which instructions lead to a match from which positions |
| `YarrLinearBacktracker` | Backreferences, on top of the table |
| `YarrLinearMatcher` | All that for one `RegExp`, and what the matches in one subject share |
| `YarrLinearFallback` | When it runs, and for how long |
| `YarrBacktrackingBudget` | Where Yarr's generated code has to count, and how it polls |

The engine generates no machine code. Which states exist is up to the subject, and the subjects that get here are often hostile.
Everything but compiling, and building a single state, can stop after some steps and go on later.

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
once, and it serves no other subject. So it begins when the automata have taken as many steps as it will at least, and from then on
gets as many as they do.

The path that finds the captures of a lookaround ends where it crosses the edge of a block as an earlier one did. Those crossings may take
`regExpLinearMemoryLimit` or four bytes per character. If they do and a long path meets none, they are forgotten, and half as many edges count.

With **backreferences** the table takes a reference to match any characters of its group. The backtracker tries only live branches, and remembers
where it has failed by instruction, position and the texts of the groups that can still be referenced from there (`LinearProgram::tagsReadLater`).
That is linear for a bounded number of short texts, as in `/(["']).*?\1/`. A lookaround without a backreference never runs on the
backtracker: the table knows where it holds. Its captures are found after the match, or, if something refers to them, on the spot, and
the table remembers what it has read for that (`LinearTable::retrace()`). Only a lookaround with a backreference of its own is run again
for each attempt. Matching backreferences is NP-hard, so no engine is linear for all.

## Counting

Backtracking counts its steps in **slices** of a few microseconds. A match that has spent its first is **over budget**. It then calls
`LinearFallback::poll()` at growing distances, and goes on where it was or returns this engine's answer as its own. It never starts over
for this engine's sake. Since time is read from the clock, steps need not be exact: they only have to make polls come.

- **Generated code** counts in the register that counts turns for `matchLimit` (`StepCounter`), and so does a `test()` that the DFG or FTL
  inlined. `planForPolls()` bounds how often a search can get to each term at one place of the subject (`Arrivals`), and only terms where
  that adds up pay. A run that is read once from `^`, or that follows a character it cannot read, does not, and most patterns count nothing.
  A run pays for what it gives back, or for what it has read where an assertion throws that away. One that begins the pattern would pay at
  every start, so in the simplest cases it skips the starts that it has ruled out instead (`skipStartsInsteadOfPaying()`). Where a loop lies in
  its cache line matters more than a payment, so the JIT pads code that polls to keep its loops where they would otherwise be. Among many
  loops that evens out and size matters more, so padding stops after 64 payments.
- **The bytecode interpreter** pays for a term, or a character of a run, when it goes back over it, and for each turn of a group. Fixed
  counts, assertions, backreferences and the enclosure pay for what they read.
- **A flat program** pays for each code unit that a run, a backreference or a walk through its table of failed searches passes, and for
  failures, turns and lookarounds. That count is apart from `remainingSteps`, by which its machines hand over to each other.
- **The code of a `RegExpMatchPlan`** never gives back a turn of a group, so only runs and loops that can match the same characters make it
  slow. Where `Planner::placeCounts()` finds too many, the plan gets no matcher and counts in a slot of the frame.

Engines that leave a match to each other pass on its `MatchingContextHolder`, which makes their polls those of one match.

With `useRegExpLinearFallbackForPolynomialTime` off, machine code counts only in patterns that can take exponential time, in the subject or in
their own size: those that go back into a repeated group, or whose choices multiply to over 1,024. The others count nothing, and `/(.*),(.*),(.*),(.*);/`
takes seconds for 200 commas. The interpreters count the same either way.

A new way to repeat work has to be paid for, and needs a line in `JSTests/stress/regexp-linear-fallback-charges.js`,
`regexp-linear-fallback-interpreter-polls.js` or `regexp-flat-program-polls.js`.

## Turns

1. This engine earns `regExpLinearEngineTimeShare` of the time that backtracking takes, less what the polls cost. Short matches earn a
   turn together. The first turn of a VM touches cold pages, so it waits for 10 ms of backtracking.
2. Until a search has taken 25 ns for each character of its subject, it is probably linear, and earns only an eighth.
3. Compiling waits until an estimate of its cost has been earned. That doubles for as long as counted repetition does not fit.
4. The matches of a global search know each other by their `JSString`, and share their earnings and their table. Each match of `/a*b|a/g` has
   read the whole subject before it polls, so what is left of a turn that answers is a **head start**, in which this engine answers before
   backtracking begins (`RegExp::LinearCode`). The next one is twice as long if backtracking was four times as slow in between. That rests on
   a sample of the text, so it is a heuristic. Time that is lost on a match which it does not finish comes out of the share.
5. Where backtracking reaches `matchLimit` or runs out of memory, this engine has a **last turn** (`LinearFallback::giveUp()`), until the match has
   had 2^21 steps and 4 for each character. If it knows by then that there is a match, its captures may take any number. Otherwise the answer
   is "no match", as without it. **A match that needs more steps gets its real answer only if it has earned them before, which depends on timing.**
   It need not be an attack: on the JIT, `/(["'])(?:(?!\1).)*\1/` is still given up on a string of 1.5 million characters.

A compiler thread cannot use the engine of the VM, so a match that polls there gets one to itself. Such matches share nothing, so the DFG
stops folding a `replace()` after 250 ms.

When the matchers of a VM exceed `regExpLinearMemoryLimit`, the least recently used are emptied. The table of an abandoned search goes with
its subject at a collection, or when its `RegExp` needs the place for another search.

`vm.regExpCache()->fallbackCounts()` has how many matches of the VM went over budget, how many of all this engine answered, how many
were given up with "no match", and the work of both sides. It always counts, so an embedder can report it from production.
`$vm.regExpLinearEngineCounts()` is for tests, which turn the clock off and notice quadratic work in a small subject by its steps.

## Compiled programs

Nothing of an automaton is in the image: it is made from the source of the pattern when a match first needs it.

- Code in an image polls through `SharedRoutine::Poll`, which also hands a long search to a flat program. A stub puts the context of its match
  on the stack, and the `RegExp` is looked up or made only at a poll.
- What machine code counts is fixed by the options of the process that builds the image. If `useRegExpLinearFallback` is off only when it runs,
  the code counts and its polls tell it to go on. `forceRegExpLinearEngine` does not reach it.
- `RegExpMatchesOverBudget` counts the matches that poll.

In `jsc`, `--useRegExpImageMode=1` runs code as for an image, and with `--useRegExpJIT=0` it runs flat programs. It also
turns to flat programs after 64 MB of code, so a fuzzer needs a new process every few thousand patterns.

## What it costs

These are times relative to Yarr before it had this engine, on x86-64 and ARM64 with LTO. The patterns are 8,155 literals from this repository
and Bun's, and the subjects are ordinary texts and strings made to match them. Savings elsewhere in the backtracking engines make up for counting
on average, but not in every case. The first four rows are for code that has run before.

| | Mean | Worst |
|---|---|---|
| JIT | 0.93 to 0.96 | 1.15 |
| Code of an image, averaged over the places that it can have in a cache line | 0.89 to 0.90 | 1.17 |
| Flat program | 0.94 to 0.95 | 1.13 |
| Bytecode | 0.77 to 0.89 | 1.07 |
| `new RegExp()` and its first match | 0.97 to 1.01 | 1.4 |
| The first search of a process | 0.99 to 1.01 | 1.4 |

The JIT generates the same code as before for 72% of them, for 94% with `useRegExpLinearFallbackForPolynomialTime` off, and for all with
`useRegExpLinearFallback` off. What is known to be slower than in the table:

- Searches that do little but pay, and patterns with thousands of alternatives that all pay: about 1.4. In bytecode, a long backreference
  with the flags `iu` in a 16-bit subject: 1.3.
- Code that counts is larger. Three or four thousand patterns that pay in several places each, used in turn, take 2 to 2.5 on ARM64.
- The code of an image is not padded, so a loop can move onto the edge of a cache line, or off it. On x86-64 that is up to a factor of 2 either way.
- The last turn, where backtracking gives up early. A flat program can do so within 0.1 ms, and the last turn can take 10 ms, or more in a long subject,
  also if the answer stays "no match". A global search goes on behind a match at which it used to end, which has added 90 ms for 8,000 characters.
- Whatever the options, the enclosure of `/.*\B.*/u` fails inside a surrogate pair. It used to end the search there, with an answer that was right
  only if the line had another `\B`. Even then, looking for it can take 6 times as long, and with the flag `s` linear instead of constant time.
  `/.*\B(?<!x.*).*/u` is quadratic unless it is counted.

## What it does not protect

These take as long as with backtracking alone, and can still end with "no match" at `matchLimit`.

By the nature of the problem:

- Backreferences to many different texts, or to a long one. `/<(\w+)>.*?<\/\1>/` is quadratic in a subject of distinct tags, and
  `/^(\w+\s?)+\1$/` is given up on a few hundred letters. If all references ignore case, texts that differ only in the case of ASCII letters are one.
- The size of the pattern. Counted repetition is unrolled, unless the subject is far too short to reach the count, and a character can cost a step
  for each instruction. `LinearCompiler` declines more than 2^18 instructions, 2^14 classes of characters, 256 lookarounds, or 8 in each other.
- The sum over different strings, such as the slices of a tokenizer.

By choice:

- Whatever this engine is not fifty times as fast at. That delays it most where its steps are slow: in random letters, `/(.)(?=.*\1)/g` stays
  quadratic up to tens of thousands of characters, and then takes 10 to 30 microseconds for each.
- A sticky pattern that is tried at every position, unless it counts for another reason. The table would serve, but every pattern of every lexer
  would have to count its steps. Off its fast path `split()` does that with any pattern: for a `RegExp` that is subclassed, frozen or has properties
  of its own, and for all of a realm that has frozen `RegExp` or its prototype, or has ever replaced `exec()` or a getter of the flags.
- Searches that alternate match by match and have no room beside each other. A `RegExp` keeps four, or only two whose tables take
  more than a quarter of `regExpLinearMemoryLimit`, and that limit is for all matchers together.
- Backreferences where one attempt loops over more than a few million characters. The stack is bounded by `maxRegExpStackSize`.
  What is remembered is bounded by half of `regExpLinearMemoryLimit`: ten million positions, divided among the texts and the loops.
- What needs a table that would exceed `maxRegExpStackSize`. It takes a bit for each instruction and 64 characters.
- Work that machine code does not count: literal text, the length of a backreference, a lazy run until it has ended, and what the pattern bounds
  by 64 steps for each term and character, with 4,096 to spare. `/^(a*)b.*?\1c/` can take quadratic time between two polls.
- `Yarr::RegularExpression` and other callers of `Yarr::interpret()` that pass no context, such as the filters of Bun's bundler plugins.
- An embedder that calls `RegExp::match()` without the `JSString`. Its matches share nothing, and neither do the restarts of a single
  one behind surrogate pairs: `/\B(?<!x[^]*)/u` is quadratic there.
- Patterns with `\p{...}` in an executable from which the tables of Unicode properties were removed by name.

## Options

| Option | Default | |
|---|---|---|
| `useRegExpLinearFallback` | true | Off, machine code counts only for `matchLimit` |
| `useRegExpLinearFallbackForPolynomialTime` | true | Off, it counts only in patterns that can take exponential time |
| `regExpLinearEngineTimeShare` | 0.02 | More ends attacks sooner, and slows other long matches down by as much |
| `regExpLinearCacheSize` | 2 MB | For each automaton of the body, and for the blocks of a table. Divided among lookarounds |
| `regExpLinearMemoryLimit` | 32 MB | For all matchers of a VM. The one used last stays even if it is larger |
| `maxRegExpStackSize` | 192 MB | Also bounds a table, unless that takes less than two bytes per character |
| `forceRegExpLinearEngine` | false | No backtracking for any supported pattern, unless the engine runs out of memory or stack |
| `useRegExpLinearAutomata` | true | Off, the table answers everything |
| `useRegExpLinearEngineClock` | true | Off, steps stand for time, so that a run can be repeated exactly |
| `regExpStepsPerSliceForTesting` | 0 | If not 0, backtracking polls and this engine can be stopped after so many steps |
| `verboseRegExpLinearEngine` | false | Logs the patterns that get here |

`PerformanceTests/RegExpLinear` has the benchmarks, and `JSTests/stress/resources/regexp-differential.js` is the fuzzer.
