//@ runDefault("--useConcurrentJIT=0", "--useConcurrentGC=0", "--slowPathAllocsBetweenGCs=3", "--jitPolicyScale=0.1")

// The boxes of a sunk array have to survive a collection in the allocation of the array itself.

function make(value, escapes) {
    let array = new Array(2);
    array[0] = null;
    array[1] = value;
    if (escapes)
        return array;
    return null;
}
noInline(make);

const scratch = [null];
for (let i = 0; i < testLoopCount * 5; ++i) {
    make(0.25, false);
    let array = make(i + 0.5, true);
    scratch[0] = -0.25;
    if (array[1] !== i + 0.5)
        throw new Error(`array ${i}: ${array[1]}`);
}
