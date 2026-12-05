export const ways = {
    async await(name) { return await import(name); },
    async return(name) { return import(name); },
    async afterAwait(name) { await null; return import(name); },
    then(name) { return Promise.resolve().then(() => import(name)).then(namespace => namespace); },
    catch(name) { return import(name).catch(() => { }); },
    finally(name) { return import(name).finally(() => { }); },
    async inFinally(name) { let promise; await Promise.resolve().finally(() => promise = import(name)); return promise; },
    async all(name) { return (await Promise.all([import(name), 1]))[0]; },
    async allSettled(name) { return (await Promise.allSettled([import(name), 1]))[0].value; },
    async forAwait(name) { for await (const namespace of [import(name)]) return namespace; },
    resolve(name) { return new Promise(resolve => resolve(import(name))); },
};
