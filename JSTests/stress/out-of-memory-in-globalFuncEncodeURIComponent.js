//@ memoryHog!
//@ if $buildType == "release" then runDefault else skip end

// The length of the result is counted before the result is made. A result that is longer than a
// string can be is out of memory, and the checks of the surrogates still come first.

function errorOf(func) {
    try {
        func();
    } catch (e) {
        return String(e);
    }
    return "no error";
}

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("expected " + expected + " but got " + actual);
}

// Three code units for each space: 3 * 2^30.
var spaces = ' '.repeat(2 ** 30);
shouldBe(errorOf(() => encodeURIComponent(spaces)), "RangeError: Out of memory");
shouldBe(errorOf(() => encodeURI(spaces)), "RangeError: Out of memory");
shouldBe(errorOf(() => escape(spaces)), "RangeError: Out of memory");
spaces = null;

// Nine code units for each U+0800: 9 * 2^28.
var wide = '\u0800'.repeat(2 ** 28);
shouldBe(errorOf(() => encodeURIComponent(wide)), "RangeError: Out of memory");
shouldBe(errorOf(() => encodeURIComponent(wide + '\ud800')), "URIError: String contained an illegal UTF-16 sequence.");
