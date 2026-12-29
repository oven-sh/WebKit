//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--validateCellLocks=2")
//@ run("allowed")
//@ mustCrash!
//@ $mistakes = %w[newTransition existingTransition transitionToCustom transitionIntoFreeSlot onThread]
//@ $mistakes += %w[accessorOverValue valueOverAccessor customOverValue valueOverCustom withoutBarrier emptyOverValue otherKind otherName fewerSlots movedByHand emptyNewSlot accessorInNewSlot valueInNewSlot] if $assertionsEnabled
//@ $mistakes.each { | name | run(name, "-e", "globalThis.mistake='#{name}'") } unless $hostOS == "windows" # It has no --signal-expected.

// Native code that breaks the rule of "Slots" in docs/ThreadsJIT.md is stopped there. No object is used afterwards, so nothing else crashes.

function make(...names) {
    const object = {};
    for (const name of names)
        object[name] = 1;
    return object;
}
const withGetter = (object, name = "x") => Object.defineProperty(object, name, { get: () => 2, configurable: true });
const imitate = (step, object, model, name = "x") => ($vm.imitateByHand(step, object, model, name), object);
// Both have the property in the first slot of the butterfly.
const makeCustom = () => $vm.createCustomTestGetterSetter();
const makeNotCustom = () => Object.assign([], { customValue: 1 });

function withFreeSlot(object) {
    $vm.toUncacheableDictionary(object).y = 1;
    delete object.y;
    return object;
}

// Each gives the arguments of the step that has to crash.
const mistakes = {
    newTransition: () => ["transition", make("x"), withGetter(make())],
    existingTransition: () => ["transition", make("x"), withGetter(make("x"))],
    transitionToCustom: () => ["transition", makeNotCustom(), makeCustom(), "customValue"],
    transitionIntoFreeSlot: () => ["transition", withFreeSlot(make("x")), withGetter(make())],

    accessorOverValue: () => ["store", make("x"), withGetter(make())],
    valueOverAccessor: () => ["store", withGetter(make()), make("x")],
    customOverValue: () => ["store", makeNotCustom(), makeCustom(), "customValue"],
    valueOverCustom: () => ["store", makeCustom(), makeNotCustom(), "customValue"],
    withoutBarrier: () => ["storeWithoutBarrier", make("x"), withGetter(make())],
    emptyOverValue: () => ["clear", make("x"), make("x")],

    otherKind: () => ["structure", make("x"), withGetter(make())],
    otherName: () => ["structure", make("x", "y"), make("x", "z")],
    fewerSlots: () => ["structure", make("x", "y"), make("x")],
    movedByHand: () => ["structure", imitate("store", make("x"), withGetter(make("x"))), withGetter(make("x"))],
    emptyNewSlot: () => ["structure", make("x"), make("x", "y")],
    accessorInNewSlot: () => ["structure", imitate("store", make(), withGetter(make())), make("x")],
    valueInNewSlot: () => ["structure", imitate("store", make(), make("x")), withGetter(make())],
};

if (globalThis.mistake === "onThread")
    new Thread(() => imitate(...mistakes.existingTransition())).join();
else if (globalThis.mistake)
    imitate(...mistakes[mistake]());
else {
    for (const prepare of Object.values(mistakes))
        prepare();
    new Thread(mistakes.existingTransition).join();

    for (const object of [make("x"), make("x"), make(..."abcdex"), $vm.toCacheableDictionary(make("x")), withFreeSlot(make("x"))]) {
        if (withGetter(object).x !== 2 || Object.defineProperty(object, "x", { value: 3 }).x !== 3)
            throw new Error("The value did not move");
    }

    const full = imitate("replace", make(..."abcde", "customValueGlobalObject"), makeCustom(), "customValueGlobalObject");
    if (typeof full.customValueGlobalObject !== "object")
        throw new Error("The custom value did not move");

    imitate("clear", make(), make("x"));
    imitate("store", make("x"), make("x"));
    imitate("store", withGetter(make()), withGetter(make()));
    imitate("storeWithoutBarrier", makeCustom(), makeCustom(), "customValue");
    imitate("transition", make("x"), Object.freeze(make("x")));
    imitate("structure", make("x"), Object.defineProperty(make("x"), "x", { enumerable: false }));
    imitate("structure", imitate("store", make(), make("x")), make("x"));

    // No code knows a slot that an uncacheable dictionary has added itself.
    const dictionary = $vm.toUncacheableDictionary(make());
    dictionary.x = 1;
    imitate("store", dictionary, withGetter(make()));
    imitate("transition", dictionary, withGetter(make()));
}
