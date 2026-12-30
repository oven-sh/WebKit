const factor = 3;
export const functions = Array.from({ length: 40 }, (_, n) => eval(`x => { ${"x = x * factor + 1 | 0;".repeat(300)} return x + ${n}; }`));
