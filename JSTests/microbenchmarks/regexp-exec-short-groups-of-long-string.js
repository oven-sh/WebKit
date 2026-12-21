// The groups of the matches in one text of 64 KiB, of 3 to 7 code units each. Each is a copy
// (JSRopeString::shouldMakeSubstringRope), and most are the same as an earlier one.
function makeText() {
    const pairs = ["abc=delta ", "fox=hotel ", "kilo=juliett ", "mike=papa "];
    let text = "";
    for (let i = 0; text.length < 65536; ++i)
        text += pairs[i % pairs.length];
    Symbol(text);
    return text;
}

function run(text) {
    const pair = /(\w+)=(\w+)/g;
    let total = 0;
    for (let i = 0; i < 8; ++i) {
        pair.lastIndex = 0;
        let match;
        while ((match = pair.exec(text)))
            total += match[1].length + match[2].length;
    }
    return total;
}
noInline(run);

const text = makeText();
const total = run(text);
if (total !== 8 * text.replace(/[= ]/g, "").length)
    throw new Error("bad total: " + total);
