// Each fragment of the URL makes another module, whose body the test provides.
export const early = 1;
export const value = await globalThis.asyncBody();
