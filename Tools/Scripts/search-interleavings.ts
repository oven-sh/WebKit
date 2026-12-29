// Runs the search of JSTests/threads/resources/interleavings.js in many processes. It prints each program that fails, and then the counts.
//
//   bun Tools/Scripts/search-interleavings.ts <jsc> [--tier dfg|ftl] [--quick] [--strict] [--jobs n] [--spaces regexp] [--from 0] [--to 1] [--minutes n] [-- options of jsc]
//
// All spaces advance together. --from and --to are fractions of each, to divide a search between machines or to go on with one.
// --quick takes the functions that have failed before, and the start of each other space. With --strict the verdict "retired" fails too.
// The exit code is 1 if a program has failed, and otherwise 2 if the time ran out.

import { execFile } from "node:child_process";
import { availableParallelism } from "node:os";
import { join } from "node:path";
import { parseArgs } from "node:util";

const defaults = { tier: "ftl", quick: false, strict: false, jobs: `${availableParallelism()}`, spaces: "^(?!.*wide)", from: "0", to: "1", minutes: "Infinity" };
const parsed = parseArgs({ allowPositionals: true, options: Object.fromEntries(Object.entries(defaults).map(([name, value]) => [name, { type: typeof value as "string" | "boolean", default: value }])) });
const flags = parsed.values as typeof defaults, [jsc, ...extraOptions] = parsed.positionals;
const tier = { dfg: 2, ftl: 3 }[flags.tier];
if (!jsc || !tier || !(+flags.jobs >= 1 && +flags.minutes > 0 && +flags.from >= 0 && +flags.from < +flags.to && +flags.to <= 1))
    throw new Error("The usage is at the top of this script.");

// As in the modes *-warm-no-cjit of run-jsc-stress-tests, with what jit-interleavings.js requires.
const options = `--validateOptions=1 --useJSThreads=1 --useJSThreadsJIT=1 --useDollarVM=1 --useConcurrentJIT=0 --useFTLJIT=${tier > 2} --numberOfGCMarkers=1 --scribbleFreeCells=1
    --thresholdForJITAfterWarmUp=10 --thresholdForJITSoon=10 --thresholdForOptimizeSoon=400 --thresholdForOptimizeAfterWarmUp=400
    --thresholdForFTLOptimizeSoon=400 --thresholdForFTLOptimizeAfterWarmUp=400 --repatchBufferingCountdown=0 --validateDoesGC=0
    --maximumFunctionForCallInlineCandidateBytecodeCostForDFG=500 --maximumFunctionForCallInlineCandidateBytecodeCostForFTL=500`.split(/\s+/);
const command = [...options, ...extraOptions, "-e", `requiredTier=${tier}`, join(import.meta.dirname, "../../JSTests/threads/resources/interleavings.js"), "-e"];

function run(script: string): Promise<{ status?: string | number | null, output: string }> {
    return new Promise(resolve => {
        const child = execFile(jsc, [...command, script], { maxBuffer: Infinity }, (error, stdout, stderr) => {
            clearTimeout(timer);
            resolve({ status: child.killed ? "five minutes without output" : error?.signal ?? error?.code, output: stderr + stdout });
        });
        const timer = setTimeout(() => child.kill("SIGKILL"), 5 * 60_000);
        child.stderr?.on("data", () => timer.refresh());
    });
}

const listing = await run("print(JSON.stringify(spacesOfInterleavings))");
if (listing.status)
    throw new Error(`${jsc}: ${listing.status} ${listing.output}`);
const spaces = Object.entries<number>(JSON.parse(listing.output.trim().split("\n").at(-1)!)).filter(([name]) => name.match(flags.spaces))
    .map(([name, size]) => {
        const batch = /unfired|first/.test(name) ? 20 : /random|racing/.test(name) ? 100 : 500, next = Math.floor(size * +flags.from);
        return { name, size, batch, next, end: Math.min(Math.floor(size * +flags.to), flags.quick ? next + 4 * batch : size), counts: { } as Record<string, number> };
    });
const furthestBehind = () => spaces.filter(space => space.next < space.end).sort((a, b) => a.next / a.size - b.next / b.size)[0];
if (!furthestBehind())
    throw new Error("There is nothing to search.");

let hasFailed = false;
async function searchBatch(space: typeof spaces[0]) {
    function record(verdict: string, description: string, detail: string) {
        space.counts[verdict] = (space.counts[verdict] ?? 0) + 1;
        if (verdict !== "right" && verdict !== "exits") {
            hasFailed ||= verdict !== "retired" || flags.strict;
            console.log(`${verdict}\t${description}\t${detail}`);
        }
    }

    let first = space.next;
    const end = space.next = Math.min(space.end, first + space.batch);
    while (first < end) {
        if (Date.now() >= deadline) {
            space.next = Math.min(space.next, first);
            return;
        }
        const { status, output } = await run(`searchInterleavings("${space.name}", { first: ${first}, count: ${end - first}, verbose: true })`);
        const [log, failures] = output.split("these programs failed:");
        const programs = log.split(RegExp(`^(?=${space.name} #\\d+$)`, "m")).filter(text => text.startsWith(space.name));
        if (!programs.length)
            throw new Error(`${jsc}: ${status} ${output}`);
        for (const text of programs) {
            // The number comes first, and then again with the program.
            const lines = text.split("\n"), [description, ...rest] = lines.slice(lines[1]?.startsWith(lines[0]) ? 1 : 0);
            const [, verdict, detail] = /^  (right|exits|retired|cold|wrong) (.*)/m.exec(text) ?? [];
            // An exception makes jsc exit with 3.
            if (!verdict || (text === programs.at(-1) && status && !(status === 3 && failures)))
                record("crash", description, `${status} ${(failures?.split(description)[1] ?? rest.join(" ")).replace(/\s+/g, " ").slice(0, 200)}`);
            else
                record(verdict, description, detail);
        }
        first += programs.length;
    }
}

const deadline = Date.now() + +flags.minutes * 60_000;
await Promise.all(Array.from({ length: +flags.jobs }, async () => {
    while (Date.now() < deadline && furthestBehind())
        await searchBatch(furthestBehind());
}));

for (const { name, size, counts } of spaces) {
    const onlyExits = !counts.right && counts.exits >= Math.min(size, 20);
    hasFailed ||= onlyExits;
    console.log(`${name}, of ${size}: ${Object.entries(counts).sort().map(([verdict, count]) => `${count} ${verdict}`).join(", ")}${onlyExits ? ". NONE RAN TO ITS END IN THE TIER" : ""}`);
}
if (!spaces.some(({ counts }) => counts.right)) {
    hasFailed = true;
    console.log("No program was right.");
}
if (hasFailed)
    console.log(`To run one again: ${jsc} ${command.join(" ")} 'searchInterleavings("<space>", { first: <number>, count: 1 })'`);
const unfinished = furthestBehind();
if (unfinished)
    console.log(`The time is up. Go on with --from ${Math.max(+flags.from, unfinished.next / unfinished.size)} --to ${flags.to}`);
process.exitCode = hasFailed ? 1 : unfinished ? 2 : 0;
