// Pieces of 5 code units of one string of 64 KiB that stays alive. Each is a copy (JSRopeString::shouldMakeSubstringRope),
// and 4096 of them are different.
function makeText() {
    let text = "";
    for (let i = 0; text.length < 65536; ++i)
        text += (i * 2654435761 >>> 0).toString(36);
    Symbol(text);
    return text;
}

function run(text, kept) {
    let total = 0;
    for (let i = 0; i < 400000; ++i) {
        const start = (i & 4095) * 7;
        const piece = text.slice(start, start + 5);
        kept[i & 1023] = piece;
        total += piece.length;
    }
    return total;
}
noInline(run);

const text = makeText();
const kept = new Array(1024).fill("");
if (run(text, kept) !== 2000000)
    throw new Error("bad total");
const startOfLast = (399999 & 4095) * 7;
if (kept[399999 & 1023] !== text.slice(startOfLast, startOfLast + 5))
    throw new Error("bad piece: " + kept[399999 & 1023]);
