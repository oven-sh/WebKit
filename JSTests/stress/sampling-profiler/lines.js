load("./samplesWithoutFrames.js", "caller relative");

var nothing;
const statements = count => "result += nothing | 0; ".repeat(count);
const lineOfInitialValue = 2;
const lineOfStatements = 4;
const lineOfReturn = 6;

// The statements make room for the bytecode offsets of other functions.
function defineFunction(name, initialValue, numberOfStatements) {
    return (0, eval)(`(function ${name}(runsStatements) {
        let result = ${initialValue};
        if (runsStatements) {
            ${statements(numberOfStatements)}
        }
        return result;
    })`);
}

// The frame of the second is where that of the first was, and finds the offset of its last statement.
const leavesOffset = defineFunction("leavesOffset", "nothing | 0", 1);
function callInTurn(first, second) {
    first(true);
    second(false);
}

function defineCaller(statementsBeforeCalls, callee, calls) {
    const caller = new Function("leavesOffset", "callee", `
        let result = 0;
        if (!callee) {
            ${statements(statementsBeforeCalls)}
        }
        for (let i = 0; i < testLoopCount; i++) {
            ${calls}
        }`);
    return () => caller(leavesOffset, callee);
}

const isNotRunOrNone = line => line === lineOfStatements || line > lineOfReturn;

function expectFewOnWrongLine(name, share, isWrong, run) {
    for (let total = 0, wrong = 0, attempts = 0; !(wrong < total * share); attempts++) {
        assert(attempts < 20, `${name}: ${wrong} of ${total}`);
        for (total = wrong = 0; total < 100;) {
            failIfOutOfTime(() => `${name}: ${wrong} of ${total}`);
            startSamplingProfiler();
            for (const end = preciseTime() + stretchInSlowBuild(0.005); preciseTime() < end;)
                run();
            pauseSamplingProfiler();
            for (const { frames } of samplingProfilerStackTraces().traces) {
                const top = frames.find(frame => frame.category !== "C/C++");
                total += top?.name === name;
                wrong += top?.name === name && isWrong(top.line);
            }
        }
    }
}
