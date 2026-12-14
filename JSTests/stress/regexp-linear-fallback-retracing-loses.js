//@ runDefault("--regExpLinearCacheSize=20000")

// The captures fill the cache, but retracing would try each of the 3000 copies at each position and run out of credit.

const regExp = new RegExp(`^(?:(\\w{1,3000}?)\\s?)+b|${"(.*),".repeat(9)}P`);
const subject = "a".repeat(50000) + ",a,,a,a,,,a,,,,a,a,a,,a".repeat(4) + ",P";
if (regExp.exec(subject)?.[0] !== subject)
    throw new Error("did not match");
