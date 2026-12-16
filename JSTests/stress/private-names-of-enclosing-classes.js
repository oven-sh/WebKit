// A function finds a private name in the names of the classes around the place where it was created: the innermost
// class that declares the name answers. Each case below creates the function at another place, or generates its code
// at another time.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + expected + " but got " + actual);
}

function shouldThrow(run, errorType, message) {
    let error;
    try {
        run();
    } catch (caught) {
        error = caught;
    }
    if (!(error instanceof errorType))
        throw new Error(message + ": expected a " + errorType.name + " but got " + error);
}

// An inner class declares a name with the spelling of an outer one, as a method where the outer one is a field.
// What the outer class creates behind the inner class has the field again.
class Outer {
    #x = "field of Outer";
    static readBefore(object) { return object.#x; }
    static Inner = class {
        #x() { return "method of Inner"; }
        static call(object) { return object.#x(); }
        static has(object) { return #x in object; }
        static Innermost = class {
            static #x = "static field of Innermost";
            static read() { return this.#x; }
            static callOuter(object) { return object.#x; }
        };
    };
    static readBehind(object) { return object.#x; }
    static readInArrow = object => (() => object.#x)();
    static has(object) { return #x in object; }
}
{
    const outer = new Outer;
    const inner = new Outer.Inner;
    shouldBe(Outer.readBefore(outer), "field of Outer", "in front of the inner class");
    shouldBe(Outer.readBehind(outer), "field of Outer", "behind the inner class");
    shouldBe(Outer.readInArrow(outer), "field of Outer", "in an arrow function behind the inner class");
    shouldBe(Outer.Inner.call(inner), "method of Inner", "inside the inner class");
    shouldBe(Outer.Inner.Innermost.read(), "static field of Innermost", "inside the innermost class");
    shouldBe(Outer.has(outer) && !Outer.has(inner), true, "`in` of the outer class");
    shouldBe(Outer.Inner.has(inner) && !Outer.Inner.has(outer), true, "`in` of the inner class");
    shouldThrow(() => Outer.readBehind(inner), TypeError, "the field of Outer read from an Inner");
    shouldThrow(() => Outer.Inner.call(outer), TypeError, "the method of Inner called on an Outer");
    shouldThrow(() => Outer.Inner.Innermost.callOuter(outer), TypeError, "the static field of Innermost read from an Outer");
}

// The names of the classes further out are found through the inner ones.
class Level1 {
    #one = 1;
    static Level2 = class {
        #two = 2;
        static Level3 = class {
            #three = 3;
            static sum(first, second, third) { return first.#one + second.#two + third.#three; }
            static sumLater(first, second, third) { return () => () => first.#one + second.#two + third.#three; }
        };
    };
}
{
    const Level2 = Level1.Level2;
    const Level3 = Level2.Level3;
    shouldBe(Level3.sum(new Level1, new Level2, new Level3), 6, "names of three classes");
    shouldBe(Level3.sumLater(new Level1, new Level2, new Level3)()(), 6, "names of three classes, two functions deep");
}

// The heritage of a class is outside of the names of that class and inside of those of the class around it. A computed
// key is inside of them.
class Around {
    #outside = "outside";
    static make() {
        return class extends (class { static readOutside = object => object.#outside; }) {
            #inside = "inside";
            static [(() => "key" + typeof (object => #inside in object))()](object) { return object.#inside; }
        };
    }
}
{
    const Made = Around.make();
    shouldBe(Made.readOutside(new Around), "outside", "a function of the heritage");
    shouldBe(Made.keyfunction(new Made), "inside", "a method under a computed key");
    shouldThrow(() => (0, eval)("class A extends (object => object.#x) { #x }"), SyntaxError, "the heritage uses a name of its own class");
}

// Field initializers and static blocks are functions of their own. Functions they create outlive them.
class Fields {
    static #count = 0;
    #later = () => this.#value;
    #value = ++Fields.#count;
    static first;
    static {
        const read = object => object.#later();
        Fields.first = read(new Fields);
    }
    static #privateMethod() { return Fields.#count; }
    static count() { return Fields.#privateMethod(); }
    get later() { return this.#later; }
}
shouldBe(Fields.first, 1, "a function made in a static block");
shouldBe(new Fields().later(), 2, "a function made by a field initializer");
shouldBe(Fields.count(), 2, "a private static method");

// The code of these members is generated when they are first called. A function inside of them is generated later still.
class Members {
    #value = 3;
    get #accessor() { return this.#value + 1; }
    set #accessor(value) { this.#value = value; }
    *generator() { yield this.#value; yield () => this.#accessor; }
    async asyncMethod() { return await this.#value; }
    async *asyncGenerator() { yield this.#value; }
    deep() {
        return () => () => () => {
            this.#accessor = 9;
            return [this.#value, this.#accessor];
        };
    }
    construct() {
        const self = this;
        // Called and constructed: two code blocks of one function.
        return function Target() {
            if (!new.target)
                return self.#value;
            this.read = self.#value;
        };
    }
}
{
    const members = new Members;
    const Target = members.construct();
    shouldBe(Target(), 3, "a function that is called");
    shouldBe(new Target().read, 3, "the same function constructed");
    const generator = members.generator();
    shouldBe(generator.next().value, 3, "a generator");
    shouldBe(generator.next().value(), 4, "an arrow function made by a generator");
    shouldBe(members.deep()()()().join(), "9,10", "three arrow functions deep");
    let fromAsync, fromAsyncGenerator;
    members.asyncMethod().then(value => { fromAsync = value; });
    members.asyncGenerator().next().then(result => { fromAsyncGenerator = result.value; });
    drainMicrotasks();
    shouldBe(fromAsync, 9, "an async method");
    shouldBe(fromAsyncGenerator, 9, "an async generator");
}

// A direct eval has the names of its caller. So do the functions and the classes that its text creates.
class Evaluates {
    #x = "field of Evaluates";
    #method() { return "method of Evaluates"; }
    direct() { return eval("this.#x"); }
    makesFunction() { return eval("(() => () => this.#method())"); }
    makesClass() {
        return eval(`(class {
            #x() { return "method of the evaluated class"; }
            static call(object) { return object.#x(); }
            static callOuter(object) { return object.#method(); }
            static evaluate(object) { return eval("object.#x()"); }
        })`);
    }
    nested() { return (() => eval("eval('(() => this.#x)')"))(); }
    indirect() { return (0, eval)("this.#x"); }
    constructsFunction() { return new Function("object", "return object.#x"); }
}
{
    const evaluates = new Evaluates;
    shouldBe(evaluates.direct(), "field of Evaluates", "a direct eval");
    shouldBe(evaluates.makesFunction()()(), "method of Evaluates", "functions made by a direct eval");
    const Evaluated = evaluates.makesClass();
    shouldBe(Evaluated.call(new Evaluated), "method of the evaluated class", "a class made by a direct eval");
    shouldBe(Evaluated.callOuter(evaluates), "method of Evaluates", "a class made by a direct eval reads the class around the eval");
    shouldBe(Evaluated.evaluate(new Evaluated), "method of the evaluated class", "a direct eval in a class made by a direct eval");
    shouldBe(evaluates.nested()(), "field of Evaluates", "a direct eval in a direct eval");
    shouldThrow(() => evaluates.indirect(), SyntaxError, "an indirect eval");
    shouldThrow(() => evaluates.constructsFunction(), SyntaxError, "the Function constructor");
}

// A class that is evaluated twice has one set of code and two sets of names.
function makeClass() {
    return class {
        #x = 1;
        static read(object) { return object.#x; }
    };
}
{
    const First = makeClass();
    const Second = makeClass();
    shouldBe(First.read(new First) + Second.read(new Second), 2, "a class evaluated twice");
    shouldThrow(() => First.read(new Second), TypeError, "the name of one evaluation read from an object of the other");
}

// A program that is decoded from a bytecode cache. Its functions are decoded when they are first called.
{
    const results = evalTwiceFromTransientBytecodeCache(`
        class Cached {
            #x = "field of Cached";
            static Inner = class {
                #x() { return "method of the inner class"; }
                static call(object) { return object.#x(); }
            };
            static read(object) { return (() => object.#x)(); }
            static evaluate(object) { return eval("(() => object.#x)")(); }
        }
        [Cached.read(new Cached), Cached.Inner.call(new Cached.Inner), Cached.evaluate(new Cached)].join();
    `);
    shouldBe(results[0], "field of Cached,method of the inner class,field of Cached", "code from a bytecode cache");
    shouldBe(results[1], results[0], "the same code evaluated again");
}

// All code is deleted. What is called again is generated again.
{
    const outer = new Outer;
    const inner = new Outer.Inner;
    const members = new Members;
    const evaluates = new Evaluates;
    const makesFunction = evaluates.makesFunction();
    $vm.deleteAllCodeWhenIdle();
    setTimeout(() => {
        fullGC();
        shouldBe(Outer.readBehind(outer), "field of Outer", "behind the inner class, generated again");
        shouldBe(Outer.Inner.call(inner), "method of Inner", "inside the inner class, generated again");
        shouldBe(members.deep()()()().join(), "9,10", "three arrow functions deep, generated again");
        shouldBe(makesFunction()(), "method of Evaluates", "functions made by a direct eval, generated again");
        shouldBe(evaluates.nested()(), "field of Evaluates", "a direct eval in a direct eval, generated again");
    });
}
