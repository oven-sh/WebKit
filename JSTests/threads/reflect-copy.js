//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

whileReshaping(o => checkCopy({ ...o }));
whileReshaping(o => checkCopy({ own: valueOf("own"), ...o }));
whileReshaping(({ k3, ["k" + 4]: k4, ...rest }) => checkCopy(rest));
whileReshaping(o => checkCopy(Object.assign({}, o)));
whileReshaping(o => checkCopy(Object.assign({}, o, makeReshapable(), o)));
whileReshaping(o => checkCopy(Object.fromEntries(Object.entries(o))));
whileReshaping(o => checkCopy(Object.create(null, Object.getOwnPropertyDescriptors(o))));
whileReshaping(o => {
    const values = Object.values(o);
    shouldBe(new Set(values).size, values.length);
    assert(values.includes(valueOf("first")) && !values.includes(undefined));
});
