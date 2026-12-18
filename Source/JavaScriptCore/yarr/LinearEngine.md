# The non-backtracking engine

Yarr backtracks, so a subject can make a match take polynomial or exponential time (ReDoS). `Yarr::matchLimit` ends only the
searches that repeat a group, and in the JIT only after half a second or more. They are then made again with a table of failed searches,
and where that does not help, the answer is "no match", right or not. This engine finds the same match and captures,
and without backreferences and very large counts it takes time linear in the subject.

It is often the slower one, though, and no match is to take longer because it exists. So every match backtracks, and counts no more than it did.
One that takes long is noticed from outside, and this engine **races** it on another thread. If that has the answer first, the match is stopped from outside.
Neither aim is met without exceptions: see "What it costs" and "What it does not protect".

## The engine

| File | What it does |
|---|---|
| `YarrLinearPattern` | Yarr's unoptimized parse tree to prioritized NFAs, over an alphabet of character classes |
| `YarrLinearAutomaton` | A tagged DFA for one NFA, built lazily in a bounded cache, and its interpreter |
| `YarrLinearTable` | For one subject, which instructions lead to a match from which positions |
| `YarrLinearBacktracker` | Backreferences and large counts, on top of the table |
| `YarrLinearMatcher` | All that for one pattern, and what the matches in one subject share |

The engine generates no machine code. Which states exist is up to the subject, and the subjects that get here are often hostile.
It needs no VM, keeps no pointer into the subject between two calls, and shares only the parser's immutable character classes with other threads.

Its work is counted in **steps** of a few nanoseconds, and it can stop after some and go on later. It cannot stop while it builds a state, computes
a block of the table, or rebuilds what the backtracker remembers. That takes microseconds as a rule, but tens of milliseconds with a full memory.
It cannot stop in compiling either, so it says beforehand how long that takes, and starts over with more steps if they turn out to be too few.

It takes any pattern that it has the memory for. Without backreferences its time is polynomial in the pattern, and with n characters it grows like this:

| Pattern | Time |
|---|---|
| Without backreferences, counters and calls (see below) | n |
| With counters or calls | About n^2, and up to n^4 for counters in each other, however deep |
| With backreferences | That times up to n for comparing texts, and n^2 for each group that is referenced. The power is higher once the memory is full |

### Automata

A **state** is the list of threads of a Pike VM, in the order backtracking would try them. For each capture bound (tag) a thread
holds where the value is, not the value. A transition carries the moves that keep that true, so one forward pass finds the start
and the end, and a second from that start the captures. A transition is built knowing the characters on both sides, so `^`, `$`, `\b`
and lookarounds of one character cost nothing when it is taken. Any other lookaround is a query on the transition, which runs the
body's own automaton, and its captures are found after the match. A full cache is cleared. Beyond 2^14 classes of characters,
256 lookarounds, or 8 in each other, the table works alone.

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

The path that finds the captures of a lookaround ends where it crosses a 16th position as an earlier one did. Those crossings may take
`regExpLinearMemoryLimit` or four bytes per character. If they do and a long path meets none, they are forgotten, and half as many positions count.

### Counts

A pattern is compiled for a length of subject, so a count that the subject cannot reach costs nothing. Small counts are unrolled. Of the others:

- One of a single character, as in `\w{1,500}`, is a **run**. The table counts it exactly, at a cost that does not depend on the number.
- Groups are unrolled by up to 24 times `regExpLinearUnrollingLimit` instructions, as far as the table has room.
- Beyond that a group gets a **counter**. The table takes it to make any number of iterations, and the backtracker counts them.

Automata need everything unrolled. Within the same bound they get a program of their own, when tables take as long as it takes to compile that.

### The backtracker

The table takes a **backreference** to match any characters of its group. With those or with counters it knows only where a thread cannot match.
The backtracker tries only live branches, and remembers where it has failed by instruction, position, count, and the texts of the groups that can
still be referenced from there (`LinearProgram::tagsReadLater`). That is linear for a bounded number of short texts, as in `/(["']).*?\1/`.

- An optional iteration that fails with some iterations left fails with fewer. So where one is likely to fail, it is first tried with all.
- A thread has one counter. A count in a count is a **call**, whose ends are remembered by where it began, and serve for any counts around it.
- A lookaround with a backreference or a counter is a call too, and so is one that captures and has a run. Any other never runs on the backtracker:
  the table knows where it holds, and finds its captures after the match, or on the spot if something refers to them.
- When its memory is full it forgets only what lies before the attempt, and what it has learned with other texts than the current ones.
  Each iteration clears the groups in it, so no loop can make it do the same work exponentially often.

## The fallback

| File | What it does |
|---|---|
| `YarrMatchingContext` | `RunningMatch`, in which a thread announces the match that it is in |
| `YarrThreadSampler` | Stops a thread now and then, to look at it |
| `YarrLinearFallback` | For one thread: which matches are raced, and how they get their answers |
| `YarrLinearRacer` | The thread of this engine, and how much time it may take |
| `YarrProcessorMeter` | Whether a processor is spare |
| `YarrKnownMatches` | The next matches of slow searches |
| `YarrInlinedTest` | Where the DFG and the FTL have put the code of a pattern |

### Samples

A thread is sampled whenever it has used the CPU for `regExpSampleInterval`.

| System | What notices that | How it is stopped |
|---|---|---|
| Linux | A timer for its user time. There is no other thread, and nothing happens while it is idle | A real-time signal |
| gVisor, FreeBSD, and Linux that refuses the timer | The **ticker**, one thread for the process | The same signal |
| macOS, Windows, and without `useRegExpSampleTimer` | The ticker | It is suspended |

The signal is `SIGRTMAX - 11` (53 on Linux), or the next lower one that is free. Its handler runs on the stack for signals if there is one, since the
thread may be in a library with tiny stacks, such as Go's. Waking the racer needs the thread's own stack, so the handler raises the next lower signal for
that. User time advances at the ticks that find the thread in user mode, so the timer itself interrupts no system call.

The ticker stops a thread only if that has been busy and may be in a match. Where only the registers tell, because it has an inlined test or compiled code, it
takes every third sample. If a suspension takes long, the next comes later, by up to 16 intervals. While all threads are idle the ticker slows down to one
tick a second, so the first attack after a long pause can run for a second before it is noticed.

A thread that is resumed can lose the rest of its time slice. So unless it has run for ten intervals without a pause, or a processor is spare, it is suspended
only at every 64th tick and when it seems to be stuck. For that, `LinearFallback::glance()` compares what can be seen of the running thread from one tick to the
next: the operands of an announced match, or else whether anything was allocated. Each such suspension doubles the ticks that the next one needs, until 64 ticks
or an answer have paid it back. Two things still wait for the 64th tick there: an unannounced match that follows a loop without any allocation, and a slow
search that alternates between patterns.

A sample can come between any two instructions, so it neither locks nor allocates. A race can begin, and a match be stopped, only at a **safe point**,
where the thread might as well have made a call:

- **Machine code** is one throughout. To stop it, the sample moves the instruction pointer to the return that follows the prologue
  (`YarrCodeBlock::exitFrom()`). So between its prologue and its returns the code must keep nothing that this return needs but the frame pointer,
  or the return address if it has no frame, and every return has to end with the same instructions. A helper that it calls is left to return first.
- **A `test()` that the DFG or the FTL has inlined** announces nothing. It is found by its address, its subject is in a register, and it is ended by
  setting those of its result.
- **The interpreters** switch on a copy of each opcode, which a sample overwrites with a **trap** (`setInterpreterTraps()`). The first that is met clears
  them all. A trap is no new case of the switch: one more way through those loops makes the compiler lay them out anew, and some patterns slower.
  An op that has begun runs to its end, and a large program gets traps only at every few samples. That function has to know the program of every `FlatProgramForm`.

A match that has been noticed ends in `RegExp::finishMatch()`, which puts the racer's answer in place of its result if it was stopped.

### Races

1. A match is raced when a second sample finds it. Matches that one sample finds, and that go on for 200 microseconds after it, add up to that.
2. The racer reads the subject where it is, and the VM keeps that alive. One whose `JSString` is not known is copied, when the match has taken
   200 times as long as that does.
3. The racer may take `regExpLinearEngineTimeShare` of the CPU time of its thread's matches, because it may be taking that from them. Compiling waits until an
   estimate of its cost has been earned.
4. A **spare processor** is free. It is not used until the match has taken 32 ns for each character, since it may only be long.
5. If the system refuses the thread, the racer works at safe points, for the same share.

Without a spare processor, an attack therefore takes 200 times what this engine needs for it. No rule that treats backtracking as a black box does
better: it can end at any moment, so all that this engine has had until then may be lost. A processor is spare if all of this holds:

- With the racer, at most half of the machine's processors are busy, and at most half of those that the process may use. Two are often the halves of one core.
- A quota of the container (cgroup v2) is at least 1.75 times what that has used since the last look. With a quota of two processors the racer runs about a
  third of the time, and with less never.
- No racer of the process has lately had to wait for a processor that seemed spare. Such a wait counts against the share: 50 ms cost the next 10 s. This finds
  a quota that cannot be seen from inside, but only after it has struck.

FreeBSD and sandboxes that hide the load have none. Windows and gVisor count CPU time in ticks of 10 to 16 ms. There the racer pays for the time for which it
is awake, and each of a series of attacks takes one or two ticks.

### Many slow matches

An attack can be many matches, each shorter than an interval, or each getting two.

- After a win the racer takes samples of its own, sooner after each win, and a match that they find is raced at once (`LinearRacer::patience()`). Each loss
  undoes a win, and so do a few samples that find nothing. The racer beats any match whose processor it takes, so a win counts only if the match has
  outlasted a random multiple of its cost.
- That leaves a millisecond for each match. So from about the fifth win in a row, each gives this engine a **head start**: for `regExpHeadStart` it goes first,
  on the thread itself, for the patterns that it has won for. That time counts as a cost of the next race. A pattern is compiled there once enough head starts
  have been left unused. It takes a `RegExp` that can ask, which an inlined `test()` and most literals of a compiled program do not have.
- Samples that find one pattern in one subject, from starts that advance by less than a character in 200 ns, are a slow **search**, such as `/a*b|a/g`, a loop of
  `exec()` or a sticky lexer. The racer then makes a **list** of its next matches, and the `RegExp` looks there before it backtracks (`RegExp::AsksFallback`). The
  first list is as long as the share pays for, and what a list saves pays for one up to eight times as long. To measure that, a coin decides for each match of the list
  whether it backtracks all the same. These **trials** are stopped when the next list is paid for. No text can predict the coin, so none loses by that on average.

Beyond that, this engine never goes first for a pattern because it has won before. Harmless subjects would take up to thousands of times as long.

### Giving up

A match that reaches `matchLimit` goes on with the table of failed searches of its flat program, as it does without this engine. A race goes on too, and can stop it there.
Where that table does not help, or backtracking runs out of memory, its "no match" may be wrong, and whether the racer was in time would decide the answer.
So the match waits for a **last turn** of this engine, until that has had `regExpStepsOfLastTurn` and 64 steps for each character. A flat program can work out
within microseconds that it would reach `matchLimit`, so behind that it has only `regExpStepsOfEarlyLastTurn` instead. Without the JIT, and for the patterns that
the JIT declines, that is so from the first match on.
If it knows by then that there is a match, its captures may take 16 times as many. After that the answer is "no match", as without it.
**A match that needs more steps gets its real answer only if the racer or earlier matches have had the rest, which depends on timing.**

It also depends on earlier subjects, because a pattern leaves the JIT for its flat program once a match has reached `matchLimit`. The racer then no longer has
the time that the JIT took, and the last turn is early. **So one hostile subject can turn the real answers for other hard ones into "no match"**, until the code is deleted.
Only if this engine has found the match in which the pattern left does it keep the long last turn, so that the same match is found again.

If a last turn finds a match, backtracking alone would have been wrong, and have ended its search there. So this engine gets a head start, and the races for the
rest of the search are free. If it finds none, or the table has had the answer, there is a head start only for each sample that such matches get.
A match that is made again for `RegExp.$1` gets as many steps as the racer can have had.

Since either can be first, all engines have to give the same answer. A bug of one is an answer that changes with the load of the machine.

### Compiled programs

Nothing of the engine is in an image: a race begins from the source of the pattern, as it does elsewhere. The code of an image cannot be
written to, and may not be readable, so it is stopped through the registers of its thread.

- `ImageSection::RegExpDetails` ends with a table of `ImageRegExpCodePart`s, which says what the frame is like at each instruction of Yarr's code.
  With it `InterruptedRegExpCode` makes that code return a failure. The caller takes the answer on the path that it has for failures.
- A stub announces nothing. A sample reads the pattern, the subject and the start from its frame, and leaves a mark there by which the next sample
  knows the match. The runtime announces the matches that it makes itself (`SearchByImageCode`).
- A stub that runs a flat program only stores its frame pointer in the `RunningMatch`. A sample reads the operands from that frame, and announces the match.
- A matcher, which is a `RegExpMatchPlan` compiled as a routine, has its operands in registers and is given its answer in them.
- A plan that is matched in place is a part of a compiled function, and nothing says what is in its registers. If it may take long even on 24
  characters (`lengthOfShortSubjectOfPlan`), it tests `Instance::regExpMatchMustPoll`, which a sample sets. That takes about five runs that can
  have the same characters, as in `/a*a*a*a*a*b/y`. Other plans do not poll.

A program without `RemovableFeature::RegExp` has no `LinearFallbackClient`, and is not sampled.

In `jsc`, `--useRegExpImageMode=1` runs code as for an image. It turns to flat programs after 64 MB of code, so a fuzzer needs a new process every few
thousand patterns. `--useRegExpJIT=0` runs flat programs, and with `--useRegExpFlatProgram=0` the bytecode interpreter.

## What it costs

The JIT, the DFG and the FTL generate the instructions that they did without this engine, and the loops of the interpreters are the same. A match stores its
operands before it begins, and tests a flag when it has ended. The way from `RegExp::match()` to the code was shortened by about as much. What remains:

- A sample takes 2 to 20 microseconds, from any JavaScript. That is up to 0.1%.
- The first VM of a thread takes 20 to 30 microseconds for the timer, or 100 to 800 for the ticker.
- A race that is lost takes 20 to 40 microseconds, and the share if no processor is spare. If one is, the process uses up to twice the CPU time meanwhile.
- It also takes memory, for each thread: a few MB without backreferences. With them 50 to 100 MB are common, and patterns that were
  made for it have taken 330. The racer frees that when it has been idle for 0.2 s, or for 5 s if it is little or for a search.
- Behind a series of attacks or a match that has reached `matchLimit`, one head start can be lost. Behind the former, races also begin early for a few milliseconds.
  With a count in the tens of thousands, a head start can run over by milliseconds.
- A match that a race stops in the JIT does not reach `matchLimit`, so its pattern stays there. Attacks that are too far apart for a series then take two intervals each,
  where backtracking alone takes half a second for the first and then has its table. For `/^(a+)+$/` on 40 letters that is 40 ms instead of 0.02. On 26 letters,
  which stay below the limit, it is 40 ms instead of 330. With backreferences, those of a series can take longer too: 1.3 ms instead of 0.3. Where the table
  soon gives up, they have taken 53 ms instead of 4, and without a spare processor 530 ms instead of 0.8.
- Under a quota that cannot be seen, one match in ten seconds can lose a period of the quota.
- Where threads are suspended, one that shares its processor can lose time slices. With strict round robin and slices of 100 ms on Linux, that was 4% without
  matches and up to 11% with them. It has not been measured on macOS or Windows.
- In a compiled program, some calls for `replace()` and `match()` take up to 15 more instructions, and each further match fewer. Images are 0.3% larger.
- A plan that polls has other loops (`emitRunOfPollingPlan()`). They take 0.9 times as long at the median, 1.25 times for chains of lazy runs, and up to
  twice as long on some subjects. None of 8,019 patterns from real programs has such a plan.
- The same instructions can take more or less time behind another caller, or at another address. Of 237,000 cases, about 10 took over 5% longer on x86-64
  and about 40 on ARM64. The worst that was found took 1.4 times as long. Those figures are older than the table behind `matchLimit`. Since then, at least 17 of 197,000 did
  on x86-64. The worst was a flat program with a dozen groups in a row, which took 0.9 times as long at a third of the addresses and 2.2 times at the others.

Only where backtracking alone cannot be trusted is there no such bound:

- The last turn can take 0.2 s, and as much for each million characters, also if the answer stays "no match". Behind a flat program that has taken 0.1 ms it can
  take 10 ms, and tens of milliseconds if it has large counts to unroll. With thousands of groups it can take 16 times as long, which is seconds.
  A pattern that keeps the long one can take the 0.2 s behind its flat program too, and one subject is enough to make it keep that. A `split()` can take one
  at each position: 16 s instead of 0.8 for a pattern with two backreferences. Like backtracking, a last turn does not notice a termination.
- A global search goes on behind a match at which it used to end.
- The patterns of two bugs, which were fixed so that all engines agree. They have other code, whatever the options, and both bugs skipped work, sometimes
  with the right answer. The enclosure of `/.*\B.*/u` now fails inside a surrogate pair, where it used to end the search. Looking for another `\B` can make a
  constant time linear, or a linear one quadratic. And a reference inside a group of its name is empty also if the name is a duplicate, so the rest of
  the pattern is tried.

## What it does not protect

These take as long as with backtracking alone, and can still end with "no match" at `matchLimit`.

By the nature of the problem:

- Backreferences to many different texts, or to a long one. Matching them is NP-hard, and the time is exponential in the number of groups that are
  referenced. `/<(\w+)>.*?<\/\1>/` is quadratic in a subject of distinct tags. So is `/^(\w+\s?)+\1$/` in one long word, and 1,700 letters can take
  more than `regExpStepsOfLastTurn`. For `/^(\w*)(\w*)(\w*)\1\2\3$/` 300 can, and with counts around such groups fewer than 200.
  Behind a flat program it takes fewer: 300 instead of 1,700, and 40 for `/^(\w+)+(\w+)+\1\2$/`.
  If all references ignore case, short texts that differ only in the case of ASCII letters are one.
- The sum over different strings, such as the slices of a tokenizer.

So that nothing else is slower:

- The first two intervals of a match. An inlined `test()` gets them each time, so a hundred attacks on it take 4 s.
- Matches of less than about a millisecond, however many they are, unless they are given up or are a search in at least 256 characters.
  Those that a table of failed searches answers behind `matchLimit` get only the head starts that their samples pay for. Behind the code of an image they take
  about half a millisecond each. A head start for each of them made attacks that alternate with harmless matches take up to six times as long.
- Without a spare processor, whatever this engine is not 200 times as fast at. `/(?=a*\n)\w\d/` takes seconds for 500,000 letters, and a backreference
  that takes this engine 0.2 s takes 40. If a list begins with such a match, the short attacks behind it wait as long for the racer.
- A plan in place that does not poll, which can take the fourth power of the length. Only a match in a loop or in the trap of a proxy is made in place, and
  only on an 8-bit subject. On more than 64 characters, the pattern must also be anchored or sticky. `/^(.*)=(.*)$/` takes 0.7 s there on 50,000 `=` and a
  newline, and `/^\s*(.*?)\s*$/` 0.6 s on 2,000 spaces in front of two lines. Outside a loop both are raced.

By choice:

- Large counts of groups in a long subject. A character can cost a step for each copy, so `/^(?:\w+?\s?){1,30000}$/` takes seconds for 100,000 letters.
  Behind a flat program, 300 letters are too many for the last turn of `/^(?:(?:\w+?\s?){1,200},?){1,200}$/`.
- Backreferences or counters where one attempt loops over millions of characters, or over fewer with counters in each other. The backtracker
  gives up beyond `maxRegExpStackSize` and `regExpLinearMemoryLimit` together. What it remembers for other texts is bounded by half of the latter:
  ten million positions, divided among the texts and the loops. So `/(.)(?=.*\1)/g` is linear for 300,000 random letters, and not for 500,000.
- A pattern of more than 2^22 instructions, or one that is too deep for the stack. Compiling it takes over three times what parsing does.
- What needs a table that would exceed `maxRegExpStackSize`. It takes a bit for each instruction and 64 characters.
- More than four slow searches that alternate. They get no lists.
- `Yarr::RegularExpression` and other callers of `Yarr::interpret()`, such as the filters of Bun's bundler plugins. They announce nothing.
- The searches of an embedder that calls `RegExp::match()` without the `JSString`. They get none either.
- The matches that the compiler makes while it builds a program. What it works out must not depend on who wins a race.
- Patterns with `\p{...}` in an executable from which the tables of Unicode properties were removed by name.

## What an embedder has to know

- Leave the two signals alone. If the action of the first is reset, the next sample ends the process. A thread that blocks it is not protected meanwhile.
- gdb stops at them unless it is told `handle SIG52 SIG53 nostop noprint pass`. A tool that counts instructions also counts the handler's.
- A seccomp filter may refuse `timer_create`, `timer_settime` and `timer_delete`. One that kills for them needs `useRegExpSampleTimer` off.
- A sample can make `poll()` or `nanosleep()` fail with `EINTR`, as a suspension by the collector can. With the timer only those of the racer do, during attacks
  and right behind a match. Under gVisor, on FreeBSD and without the timer, it can happen to any busy thread.
- The last reference to an external string can be dropped during a match. `VM::isCollectorBusyOnCurrentThread()` is true meanwhile.
- The engine gives up if its table, its stack or what it remembers cannot grow. If its other allocations fail, it crashes, as most of JSC does.
- Hold a `ThreadSuspendLocker` in `execve()` and `ExitProcess()`.
- Machine code is stopped by setting the thread's registers. By the vendors' documentation, macOS ends a process for that if it has the entitlement
  `com.apple.security.hardened-process.platform-restrictions`, and Windows refuses it under CET with strict validation of the instruction pointer. Such a
  program needs `useRegExpLinearFallback` off.

## Options

| Option | Default | |
|---|---|---|
| `useRegExpLinearFallback` | true | Off, there are no samples, no races and no last turns |
| `regExpSampleInterval` | 20 ms | Less ends attacks sooner. It costs all JavaScript |
| `regExpLinearEngineTimeShare` | 0.005 | More ends attacks sooner where no processor is spare, and slows other long matches down by as much |
| `useRegExpSpareProcessor` | true | Off, the share also bounds the CPU time of the process |
| `regExpHeadStart` | 0.1 ms | More ends a series of attacks sooner, and can delay what follows it by about as much |
| `useRegExpLastTurn` | true | Off, a match that backtracking gives up before the racer has won is "no match" |
| `regExpStepsOfLastTurn` | 2^26 | More leaves fewer wrong answers, and lets an attack that stays unanswered take longer |
| `regExpStepsOfEarlyLastTurn` | 2^21 | The same behind a flat program |
| `regExpLinearCacheSize` | 2 MB | For each automaton of the body, and for the blocks of a table. Divided among lookarounds |
| `regExpLinearMemoryLimit` | 32 MB | For the matchers of a racer, for those of its thread's last turns, and for a list. The matcher in use stays even if it is larger |
| `regExpLinearUnrollingLimit` | 2^14 | Larger counts get counters |
| `maxRegExpStackSize` | 192 MB | Also bounds a table, unless that takes less than two bytes per character |
| `forceRegExpLinearEngine` | false | No backtracking, unless the engine runs out of memory or stack |
| `useRegExpLinearAutomata` | true | Off, the table answers everything |
| `useRegExpFlatProgram` | true | Off, the bytecode interpreter has every pattern that gets no machine code, and there is no table of failed searches |
| `useRegExpSampleTimer` | true | Off, threads are suspended on Linux too |
| `useRegExpRacerThread` | true | Off, as if the system had refused it |
| `refuseRegExpSampleTimerForTesting` | false | The ticker sends the signal |
| `regExpStepsPerSliceForTesting` | 0 | If not 0, this engine is stopped and resumed after so many steps |
| `verboseRegExpLinearEngine` | false | Logs the patterns that get here |

`LinearFallback::forCurrentThread().counts()` has how many matches were raced, how many this engine answered, and how many were given up with "no match".
It always counts, so an embedder can report it from production. `$vm.regExpLinearEngineCounts()` is the same for tests. With
`--useRegExpSampleTimer=0 --regExpSampleInterval=0.05 --regExpLinearEngineTimeShare=1`, any match of a fraction of a millisecond is raced.

`PerformanceTests/RegExpLinear` has the benchmarks, and `JSTests/stress/resources/regexp-differential.js` is the fuzzer.
