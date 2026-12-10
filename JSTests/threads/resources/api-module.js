globalThis.evaluations = (globalThis.evaluations ?? 0) + 1;

export class Foo { }
export const singleton = new Foo;
export let count = 0;
export function increment() {
    return ++count;
}
