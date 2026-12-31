//@ slow!
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=50", "--jsThreadsPreemptAtPolls=1000")

// The change is made on the reader's own VM, while the reader is switched out at a poll or is parked.
globalThis.hotRaceOptions = { seed: 1, trials: 1, roles: ["idle", "read", "change"], ...globalThis.hotRaceOptions };
for (const name of ["properties", "assumptions", "elements", "library", "tiers"])
    load(`./jit-${name}.js`, "caller relative");
