# What is exposed to other threads

**Measurements only. Nothing here tracks exposure, and the simulation is unsafe if more than one thread runs JavaScript.** The question was whether
optimized code could be the ordinary code wherever no other thread can interfere, with the forms of [ThreadsJIT.md](ThreadsJIT.md) as the fallback.

| Candidate | An access qualifies if | What it would need |
| --- | --- | --- |
| Local | No other thread can reach the object | A barrier in front of each store, also in C++ and in the embedder, and a bit in the header |
| Or unchanged | The same, or it reads what has not changed since it was exposed | Also that the first writer waits for the code of the readers |
| Own | The thread has made the object, and no other has written to it | An owner that outlasts collections, a test at each read, and that a foreign writer waits for the owner's code |

## Counts

`--countExposure=1` counts in Baseline code, and prints a line for each site at the exit. Use it with `--useGC=0 --useDFGJIT=0 --useConcurrentJIT=0 --thresholdForJITAfterWarmUp=0`.
Of C++ it follows only the methods of arrays and collections, and `Atomics`. Anything else is exposed when another VM first uses it. Variables that would be folded are left out.

The percentage of reads and of writes at sites that fail less than once in a thousand times:

| | Local | Or unchanged | Own, or likely to be folded |
| --- | --- | --- | --- |
| Prettier, one copy for 6 Threads | 69, 100 | 100, 100 | 78, 100 |
| tsc, a copy for each of 6 Threads | 99, 100 | 100, 100 | 100, 100 |
| Prettier, loaded by the main thread for one Thread | 58, 82 | 90, 82 | 77, 84 |
| tsc, likewise | 31, 62 | 44, 62 | 81, 78 |
| 19 programs of JetStream 2, likewise | 63, 80 | 81, 80 | 89, 90 |
| 22 programs of Bun's `bench/threads` | 52, 81 | 84, 81 | 69, 81 |

## Times

`--simulateExposure` takes the bits of `ExposureSimulation`. Its tests never fail. `--functionsWithExposure` lists the functions that keep the fallback, from the counts. Those are not inlined into the others.

CPU time over that without threads, on one Thread on Linux x86-64. The means are good to 1%, and Prettier and tsc to about 3%.

| | Bits | JetStream | Prettier | tsc | 16 of `bench/threads` |
| --- | --- | --- | --- | --- | --- |
| The forms for threads | 0 | 1.80 | 1.19 | 1.23 | 1.36 |
| With patched invalidation points, as are all below | 16 | 1.68 | 1.13 | 1.21 | 1.31 |
| Local or unchanged, if all qualified | 887 | 1.12 | 1.08 | 1.15 | 1.17 |
| With the fallback | 9079 | 1.30 | 1.07 | 1.15 | 1.17 |
| Own, if all qualified | 4735 | 1.18 | 1.04 | 1.14 | 1.19 |
| With the fallback | 4735 | 1.43 | 1.13 | 1.16 | 1.22 |

No row pays for publishing or for waiting. The least that publishing costs (`$vm.simulatePublication()`) is 18% of splay and 77% of `exchange.mjs`.
If a site gives up once a quarter of its objects are published, and makes the rest exposed, 99% of that work goes away. Neither program is then slower than in the second row.
