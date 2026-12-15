// Everyday patterns on harmless input, warmed up. From the root of the checkout: jsc <options> throughput.js [-- <filter>]
// Prints the name, microseconds for one pass, and a checksum.

let seed = 1;
const random = n => (seed = Math.imul(seed, 1103515245) + 12345 >>> 0, (seed >>> 8) % n);
const pick = list => list[random(list.length)];
const times = (n, f) => Array.from({ length: n }, f);
const toASCII = text => Array.from(text, c => String.fromCharCode(c.charCodeAt(0) & 127)).join("");

const prose = toASCII(readFile("Introduction.md"));
const code = toASCII(readFile("PerformanceTests/ARES-6/Babylon/index.js"));
const words = prose.toLowerCase().split(" ").filter(word => word.length > 2 && [...word].every(c => c >= "a" && c <= "z"));
const word = () => pick(words);
const hex = n => times(n, () => random(16).toString(16)).join("");
const ip = () => times(4, () => random(256)).join(".");
const path = () => "/" + times(1 + random(4), word).join("/") + pick(["", ".js", ".ts", ".html", ".json"]);
const url = () => `${pick(["http", "https"])}://${word()}.${pick(["com", "org", "co.jp"])}${pick(["", ":8080"])}${path()}${random(2) ? `?${word()}=${word()}` : ""}${random(4) ? "" : "#" + word()}`;
const email = () => `${word()}${pick(["", ".", "_"])}${word()}${random(10) ? "@" : " "}${word()}.com`;
const date = () => new Date(1e12 + random(1e7) * 77777).toISOString();
const logLine = () => `${ip()} - ${word()} [${date()}] "${pick(["GET", "POST"])} ${path()} HTTP/1.1" ${pick([200, 200, 404, 500])} ${random(99999)} "${url()}"`;
const log = times(1000, logLine).join("\n");
const mixed = times(20000, () => random(40) ? word() : pick([url, email, ip, date])()).join(" ");
const html = times(2000, () => random(20) ? `<${pick(["p", "div", "a"])} class="${word()}">${times(random(10), word).join(" ")}</p>` : `<!-- ${times(12, word).join(" ")} -->`).join("\n");
const dna = times(100000, () => pick("acgt")).join("");
const japanese = times(40000, () => random(200) ? pick(["正規表現", "の", "を", "エンジン", "する", "、", "。\n", "文字列", "は", "ことが", " JIT "]) : pick(["\u{1f600}", "2026年12月"])).join("");

const count = (regExp, text) => () => { let sum = 0; while (regExp.test(text)) sum += regExp.lastIndex; return sum; };
const execAll = (regExp, text) => () => { let sum = 0; for (let match; match = regExp.exec(text);) sum += match.index + (match[1]?.length ?? 0); return sum; };
const replace = (regExp, text, to) => () => text.replace(regExp, to).length;
// A function of its own with the literal in it, so that the DFG can inline the test.
const each = (expression, make) => new Function("lines", `let sum = 0; for (let i = 0; i < lines.length; ++i) sum += ${expression}; return sum;`).bind(null, times(2000, make));
const testEach = (regExp, make) => each(`${regExp}.test(lines[i]) ? 1 : 0`, make);
const execEach = (regExp, make) => each(`${regExp}.exec(lines[i])?.[1]?.length ?? 0`, make);

const benchmarks = {
    "search/ignore-case": count(/javascriptcore/gi, prose),
    "search/alternation": count(/Safari|Chrome|Firefox|Bugzilla|Xcode/g, prose),
    "search/keywords": count(/\b(?:break|case|catch|class|const|continue|default|else|for|function|if|let|new|return|switch|this|throw|var|while)\b/g, code),
    "search/200-words": count(new RegExp([...new Set(words)].slice(300, 500).join("|"), "g"), prose),
    "search/words": count(/\w+/g, prose),
    "search/suffix": count(/[a-z]+ing\b/g, prose),
    "search/counted": count(/[a-q][^u-z]{13}x/g, prose),
    "search/email": count(/[\w.+-]+@[\w.-]+\.[\w.-]+/g, mixed),
    "search/uri": count(/\w+:\/\/[^\/\s?#]+[^\s?#]+(?:\?[^\s#]*)?(?:#\S*)?/g, mixed),
    "search/ip": count(/(?:(?:25[0-5]|2[0-4]\d|[01]?\d\d?)\.){3}(?:25[0-5]|2[0-4]\d|[01]?\d\d?)/g, mixed),
    "search/dna": count(/[cgt]gggtaaa|tttaccc[acg]/gi, dna),
    "search/line": count(/^.* 500 .*$/gm, log),
    "search/string": count(/"(?:[^"\\]|\\.)*"/g, code),
    "search/comment": count(/<!--[\s\S]*?-->/g, html),
    "validate/digits": testEach(/^\d+$/, () => random(4) ? "" + random(1e7) : word()),
    "validate/identifier": testEach(/^[A-Za-z_$][\w$]*$/, word),
    "validate/extension": testEach(/\.(?:js|ts|json)$/, path),
    "validate/prefix": testEach(/^https?:\/\//, url),
    "validate/uuid": testEach(/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i, () => [8, 4, 4, 4, 12].map(hex).join("-")),
    "validate/email": testEach(/^[^\s@]+@[^\s@]+\.[^\s@]+$/, email),
    "validate/hostname": testEach(/^(?:[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z]{2,}$/, () => times(3, word).join(".")),
    "validate/base64": testEach(/^(?:[A-Za-z0-9+\/]{4})*(?:[A-Za-z0-9+\/]{2}==|[A-Za-z0-9+\/]{3}=)?$/, () => btoa(url())),
    "capture/date": execEach(/^(\d{4})-(\d\d)-(\d\d)T(\d\d):(\d\d):(\d\d)(?:\.(\d+))?Z$/, date),
    "capture/url": execEach(/^(([^:\/?#]+):)?(\/\/([^\/?#]*))?([^?#]*)(\?([^#]*))?(#(.*))?/, url),
    "capture/semver": execEach(/^v?(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(?:-([\w-]+(?:\.[\w-]+)*))?$/, () => times(3, () => random(30)).join(".") + pick(["", "", "-beta.2"])),
    "capture/log": execEach(/^(\S+) (\S+) (\S+) \[([^\]]+)\] "(\w+) (.*?) HTTP\/[\d.]+" (\d+) (\d+) "(.*)"$/, logLine),
    "capture/dirname": execEach(/^(.*)\/(.*?)(\.[^.]*)?$/, path),
    "capture/header": execEach(/^\s*([\w-]+)\s*:\s*(.*?)\s*$/, () => `${word()}: ${url()}`),
    "capture/tag": execAll(/<(\w+)((?:\s+\w+="[^"]*")*)\s*>/g, html),
    "capture/link": execAll(/\[([^\]]*)\]\(([^)]*)\)/g, prose),
    "capture/tokens": execAll(/(\s+)|([A-Za-z_$][\w$]*)|(\d+)|("(?:[^"\\\n]|\\.)*")|(\/\/.*)|([^])/y, code),
    "replace/escape": replace(/[&<>"']/g, html, "_"),
    "replace/spaces": replace(/\s+/g, code, " "),
    "replace/trim": replace(/^[ \t]+|[ \t]+$/gm, code, ""),
    "replace/camel-case": replace(/([a-z])([A-Z])/g, code, "$1-$2"),
    "lookaround/call": count(/\w+(?=\()/g, code),
    "lookaround/behind": count(/(?<=this\.)\w+/g, code),
    "lookaround/password": testEach(/^(?=.*[a-z])(?=.*[A-Z])(?=.*\d).{8,}$/, () => word() + pick(["X", ""]) + random(999)),
    "lookaround/thousands": replace(/\B(?=(?:\d{3})+(?!\d))/g, log, ","),
    "lookaround/wrap": count(/(?![^\n]{1,80}$)([^\n]{1,80})\s/g, prose),
    "lookaround/tempered": count(/<!--(?:(?!-->)[^])*-->/g, html),
    "utf16/katakana": count(/[ァ-ー]+/g, japanese),
    "utf16/date": execAll(/(\d+)年(\d+)月/g, japanese),
    "utf16/letters": count(/\p{L}+/gu, japanese),
    "utf16/emoji": count(/\p{Emoji_Presentation}/gu, japanese),
};

for (const [name, run] of Object.entries(benchmarks)) {
    if (!name.includes(globalThis.arguments?.[0] ?? ""))
        continue;
    const samples = [];
    for (let i = 0; i < 30; ++i) {
        const start = preciseTime();
        let passes = 0;
        do {
            run();
            ++passes;
        } while (preciseTime() - start < 0.005);
        samples.push((preciseTime() - start) / passes);
    }
    print(name, (samples.slice(15).sort((a, b) => a - b)[7] * 1e6).toFixed(2), run());
}
