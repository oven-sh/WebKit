function fill(collection, add) {
    const refs = [];
    for (let i = 0; i < 1000; i++) {
        const object = { i };
        add(collection, object);
        refs.push(new WeakRef(object));
    }
    return refs;
}

for (const [Collection, add] of [[Map, (map, value) => map.set(value, value)], [Set, (set, value) => set.add(value)]]) {
    for (const empty of [collection => collection.clear(), collection => collection.forEach(value => collection.delete(value))]) {
        const collection = new Collection;
        const refs = fill(collection, add);
        // The iterator holds the first table, and through it every later one.
        const iterator = collection.values();
        iterator.next();
        empty(collection);
        add(collection, "last");

        releaseWeakRefs();
        fullGC();
        const alive = refs.filter(ref => ref.deref()).length;
        if (alive > 50)
            throw new Error(`${alive} removed entries of a ${Collection.name} are alive`);
        const rest = [...iterator].join();
        if (rest !== "last")
            throw new Error(`bad rest: ${rest}`);
    }
}
