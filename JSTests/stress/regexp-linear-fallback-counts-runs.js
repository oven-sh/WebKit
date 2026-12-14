//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")

// Each reads the rest of the subject from every position and hardly goes back. That takes minutes unless what a run reads is counted.

const subject = "a".repeat(1000000) + "\nb!";
for (const regExp of [/(?:a|c)a*b|!/, /(?:a|c)[a-]*b|!/, /(?:a|c).*?b|!/, /(?=a*\n)\w\d|!/, /a+(^)b|\b!/]) {
    const match = regExp.exec(subject);
    if (match?.index !== subject.length - 1)
        throw new Error(`${regExp} matched at ${match?.index}`);
}
if (/.*a.*$/.test(subject))
    throw new Error("matched a line that is not the last");
