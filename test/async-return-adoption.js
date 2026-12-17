// The async-function return adoption law.
// Node-true law (spec sec-promise-resolve):
// IsPromise(x) ⇒ Get(x, "constructor") under absorb; SameValue(%Promise%)
// rides; anything else NewPromiseCapability(%Promise%) + Call(resolve, x);
// a poisoned getter rejects the async promise with the abrupt value.
// A plain thenable (no internal slots) never reads the getter — assimilation
// happens through the thenable job, Get(x, "then") under absorb.
// Chains are sequential (each pins its own observable order); independent
// concurrent chains are not byte-pinnable across engines.
(async () => {
    // 1. plain thenable: return adopts via the thenable job
    const thenable = { then(resolve) { console.log("then called"); resolve(42); } };
    console.log("1 resolved:", await (async function f() { return thenable; })());

    // 2. plain thenable whose constructor getter throws —
    // never fired (not IsPromise); the thenable job resolves fine
    const poisonCtor = { get constructor() { throw new Error("ctor-get"); }, then(res) { res("fine"); } };
    console.log("2 resolved:", await (async function f() { return poisonCtor; })());

    // 3. IsPromise with a poisoned own constructor getter —
    // the Get fires and the async promise rejects with the abrupt value
    const p3 = new Promise(r => r(1));
    Object.defineProperty(p3, "constructor", { get() { throw new Error("ctor-get"); } });
    try {
        await (async function f() { return p3; })();
        console.log("3 resolved (unexpected)");
    } catch (e) {
        console.log("3 rejected:", e.message);
    }

    // 4. IsPromise with an observable constructor getter returning %Promise% —
    // the getter fires, the async promise adopts (identity ride)
    const p4 = new Promise(r => r(1));
    Object.defineProperty(p4, "constructor", { get() { console.log("ctor get fired"); return Promise; } });
    console.log("4 resolved:", await (async function f() { return p4; })());

    // 5. IsPromise with a custom (non-%Promise%) own constructor — capability lane
    const p5 = new Promise(r => r("x"));
    Object.defineProperty(p5, "constructor", { value: class CustomPromise {} });
    console.log("5 resolved:", await (async function f() { return p5; })());

    // 6. real promise return — unchanged law
    console.log("6 resolved:", await (async function f() { return Promise.resolve(7); })());

    // 8. async generator body return with the poisoned-constructor promise —
    // the same sec-promise-resolve law on the AsyncGeneratorAwaitReturn lane
    const p8g = new Promise(r => r(1));
    Object.defineProperty(p8g, "constructor", { get() { throw new Error("ctor-get"); } });
    try {
        await (async function* g() { return p8g; })().next();
        console.log("8 resolved (unexpected)");
    } catch (e) {
        console.log("8 rejected:", e.message);
    }

    // 9. async generator body return with an observable %Promise% constructor getter
    const p9g = new Promise(r => r(1));
    Object.defineProperty(p9g, "constructor", { get() { console.log("9 ctor get fired"); return Promise; } });
    const r9 = await (async function* g() { return p9g; })().next();
    console.log("9 next:", r9.done, r9.value);

    // 7. tick interleave: the tick fires after everything this chain settles
    const p7 = new Promise(r => r(1));
    Object.defineProperty(p7, "constructor", { get() { console.log("7 ctor get fired"); return Promise; } });
    const v7 = await (async function f() { return p7; })();
    console.log("7 resolved:", v7);
    setTimeout(() => console.log("7 tick"), 5);
})();
