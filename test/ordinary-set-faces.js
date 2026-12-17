// OrdinarySet faces on the carrier containers :
// the receiver-tag rendering in the refusal messages and the
// SetPrototypeOf non-extensibility law — probed node-true and pinned
// byte for byte. Node 26 is the oracle. (The species flows that produce
// TypedArray receivers through Array.prototype.slice live in species.js.)
// mikro is strict-universe only; the directive keeps node on the same
// (spec) semantics — the sloppy silent-drop face is the deviation tier,
// not corpus material.
"use strict";

const show = (label, f) => {
    try { f(); console.log(label, "ok"); }
    catch (e) { console.log(label, e.constructor.name + "|" + e.message); }
};

// — ArrayBuffer.prototype.detached exists: getter-only, always false
// (nothing detaches in the mikro profile — the bracket is loud)
console.log("detached reads false:", new ArrayBuffer(8).detached);
console.log("detached desc:", JSON.stringify(
    Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, "detached"),
    (k, v) => typeof v === "function" ? "f" : v));
console.log("detached set is undefined:",
    Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, "detached").set === undefined);
show("detached write", () => { new ArrayBuffer(8).detached = true; });

// — getter-only accessor refusals, per receiver kind
show("ta length write", () => { new Uint8Array(2).length = 5; });
show("ta byteLength write", () => { new Uint8Array(2).byteLength = 5; });
show("ta buffer write", () => { new Uint8Array(2).buffer = new ArrayBuffer(8); });
show("ta BYTES_PER_ELEMENT write", () => { new Uint8Array(2).BYTES_PER_ELEMENT = 8; });
show("ab byteLength write", () => { new ArrayBuffer(8).byteLength = 5; });
show("dv buffer write", () => { new DataView(new ArrayBuffer(8)).buffer = new ArrayBuffer(8); });
show("dv byteLength write", () => { new DataView(new ArrayBuffer(8)).byteLength = 5; });
show("dv byteOffset write", () => { new DataView(new ArrayBuffer(8)).byteOffset = 5; });

// — an index define on a too-small TypedArray species result refuses like node
{
    const a = [9, 11, 13];
    const zero = new Int16Array(0);
    a.constructor = { [Symbol.species]: function S(len) { return zero; } };
    show("slice into 0-length TA", () => { a.slice(0, 2); });
}
{
    const a = [1, 2, 3];
    a.constructor = { [Symbol.species]: function S(len) { return new Uint8Array(len); } };
    show("slice defines into a fresh TA, then refuses on length", () => { a.slice(0, 2); });
}

// — the inherited non-writable data arm blocks on the descriptor's owner
// (plain user proto → #<Object>; the kind proto → [object <Kind>])
{
    const t = new Int16Array(2);
    Object.setPrototypeOf(t, Object.freeze({ custom: 1 }));
    show("ta blocked by frozen plain proto", () => { t.custom = 2; });
}
{
    const b = new ArrayBuffer(8);
    Object.setPrototypeOf(b, Object.freeze({ byteLength: 1 }));
    show("ab blocked by frozen plain proto", () => { b.byteLength = 2; });
}
show("ta kind data write", () => { new Int16Array(1).BYTES_PER_ELEMENT = 4; });

// — setPrototypeOf: non-extensible intermediates are legal, only the
// target's own extensibility gates the retarget; the cycle still fires
{
    const tgt = {};
    show("non-extensible intermediate is legal", () => { Object.setPrototypeOf(tgt, Object.preventExtensions({})); });
}
{
    const frzPlain = Object.preventExtensions({});
    show("non-extensible plain target", () => { Object.setPrototypeOf(frzPlain, {}); });
}
{
    const frzC = new (class C {})();
    Object.preventExtensions(frzC);
    show("non-extensible class target", () => { Object.setPrototypeOf(frzC, {}); });
}
{
    const frzArr = Object.preventExtensions([]);
    show("non-extensible array target", () => { Object.setPrototypeOf(frzArr, {}); });
}
{
    const frzTa = Object.preventExtensions(new Uint8Array(1));
    show("non-extensible ta target", () => { Object.setPrototypeOf(frzTa, {}); });
}
{
    const frzAb = Object.preventExtensions(new ArrayBuffer(8));
    show("non-extensible ab target", () => { Object.setPrototypeOf(frzAb, {}); });
}
{
    const frzDv = Object.preventExtensions(new DataView(new ArrayBuffer(8)));
    show("non-extensible dv target", () => { Object.setPrototypeOf(frzDv, {}); });
}
{
    const frzFn = Object.preventExtensions(function f() {});
    show("non-extensible fn target", () => { Object.setPrototypeOf(frzFn, {}); });
}
{
    const cycA = {};
    const cycB = Object.create(cycA);
    show("cyclic retarget", () => { Object.setPrototypeOf(cycA, cycB); });
}

// — Array.fromAsync with a constructor whose exotic result carries the
// length work (spec: Construct(C) with no args; the final Set rides
// Set(A, "length", k, true)) — probed node-true
(async () => {
    await (async () => {
        const r = await Array.fromAsync.call(function Ctor() { return new Uint8Array(6); }, [1, 2]);
        console.log("ta factory:", ArrayBuffer.isView(r), r.length);
    })();
    await (async () => {
        const t2 = new Uint8Array(6);
        Object.defineProperty(t2, "length", { get() { return 9; } });
        const r = await Array.fromAsync.call(function Ctor2() {
            const t = new Uint8Array(6);
            Object.setPrototypeOf(t, t2);
            return t;
        }, [1, 2]);
        console.log("ta+retarget getter:", r.length);
    })();
    await (async () => {
        const t2 = new Uint8Array(6);
        let fired = -1;
        Object.defineProperty(t2, "length", { get() { return 9; }, set(v) { fired = v; } });
        await Array.fromAsync.call(function Ctor3() {
            const t = new Uint8Array(6);
            Object.setPrototypeOf(t, t2);
            return t;
        }, [1, 2]);
        console.log("ta+retarget setter fired with:", fired);
    })();
    await (async () => {
        const r = await Array.fromAsync.call(function Ctor4() { return new ArrayBuffer(8); }, [1, 2]);
        console.log("ab factory names:", Object.getOwnPropertyNames(r).join(","), "len:", r.length);
    })();
    // — the own tier of the fromAsync Set law —
    await (async () => {
        try {
            await Array.fromAsync.call(function Ctor5() {
                const o = {};
                Object.defineProperty(o, "length", { value: 99, writable: false, configurable: true, enumerable: true });
                return o;
            }, [1, 2]);
            console.log("ro factory: resolved");
        } catch (e) {
            console.log("ro factory:", e.constructor.name + "|" + e.message);
        }
    })();
    await (async () => {
        try {
            await Array.fromAsync.call(function Ctor6() { return Object.preventExtensions({}); }, [1, 2]);
            console.log("non-ext factory: resolved");
        } catch (e) {
            console.log("non-ext factory:", e.constructor.name + "|" + e.message);
        }
    })();
    await (async () => {
        try {
            await Array.fromAsync.call(function Ctor7() { return function f() { return 1; }; }, [1, 2]);
            console.log("fn factory: resolved");
        } catch (e) {
            console.log("fn factory:", e.constructor.name + "|" + e.message);
        }
    })();
    await (async () => {
        try {
            await Array.fromAsync.call(function Ctor8() {
                const f = function g() { return 1; };
                Object.defineProperty(f, "length", { get() { return 9; } });
                return f;
            }, [1, 2]);
            console.log("fn acc factory: resolved");
        } catch (e) {
            console.log("fn acc factory:", e.constructor.name + "|" + e.message);
        }
    })();
    await (async () => {
        const r = await Array.fromAsync.call(function Ctor9() {
            const f = function g() { return 1; };
            Object.defineProperty(f, "length", { value: 42, writable: true, configurable: true });
            return f;
        }, [1, 2]);
        console.log("writable fn factory:", r.constructor.name, r.length, Object.keys(r).join(","));
    })();
})();
