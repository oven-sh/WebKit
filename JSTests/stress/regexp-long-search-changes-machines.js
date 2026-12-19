//@ runDefault
//@ runDefault("--useRegExpImageMode=1")
//@ runDefault("--useRegExpJIT=0")

// Behind its first 512 steps another machine goes on with a search, from where the first one stands. Subjects of many lengths in front of the match let that happen at every kind of step.

const patterns = [
    [/(?:(?:a|b??|)*c){3}d/, "abcd"], [/(?:(x)|y)(?:(?:\1z|)*w){2}v/, "xyzwv"], [/(?:(a)|b|)*(?:c|\1d){2}d/, "abcd"], [/(?:(?:(a)|(b)|)*?c){2,3}\2d/, "abcd"], [/(?:(a*)(b?)c?)*\1\2d/, "abcd"],
    [/(?:(?=(a|ab))\1?b?|c)*d/, "abcd"], [/(?:(?!ab)a|(b)|)*c(?:\1|d)d/, "abcd"], [/(?:a(?:b|(c)|)*)+d/, "abcd"], [/(?:(?:a|(b)){2}|c??|)*?(?:\1d|cd)/, "abcd"], [/((?:a|b|c??)*)(?:cc|\1)d/, "abcd"],
];
let state = 1;
const random = below => (state = (Math.imul(state, 1103515245) + 12345) & 0x7fffffff) % below;
const answer = (match, offset) => match && JSON.stringify([match.index - offset, ...match]);

for (const [regExp, letters] of patterns) {
    for (let i = 0; i < 700; ++i) {
        let end = "";
        for (let left = 1 + random(9); left--;)
            end += letters[random(letters.length)];
        let front = "";
        for (let left = 60 + (i >> 1); left--;)
            front += letters[left % (letters.length - 1)] + (left % 3 ? "" : ";");
        front += ";";
        // What a match could begin with in front is cut off by a character that no match has.
        if (regExp.test(front))
            continue;
        const expected = answer(regExp.exec(end), 0), actual = answer(regExp.exec(front + end), front.length);
        if (actual !== expected)
            throw new Error(`${regExp} on ${end} behind ${front.length} characters: expected ${expected} but got ${actual}`);
    }
}
