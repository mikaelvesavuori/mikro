'use strict';
// the [[Construct]] law for natives.
// mikro marks genuine constructors by the methods link planted at boot;
// every other native is call-only and refuses, exactly as node.
// Node 26.15.0 oracle — every line byte-pinned against node.

const t = (name, fn) => {
  try { fn(); console.log(name, "constructs"); }
  catch (e) { console.log(name, e.constructor.name); }
};

t("Math.max", () => new Math.max(1));
t("Array.isArray", () => new Array.isArray([]));
t("Array.of", () => new Array.of(1));
t("Object.keys", () => new Object.keys({}));
t("Object.defineProperty", () => new Object.defineProperty({}, "a", {}));
t("Number.isFinite", () => new Number.isFinite(1));
t("String.fromCharCode", () => new String.fromCharCode(65));
t("String.raw", () => new String.raw`x`);
t("String.prototype.charAt", () => new String.prototype.charAt(0));
t("Array.prototype.map", () => new Array.prototype.map(() => 1));
t("JSON.parse", () => new JSON.parse("1"));
t("Iterator", () => new Iterator());
t("parseInt", () => new parseInt("1"));
t("isNaN", () => new isNaN(1));
t("decodeURI", () => new decodeURI("x"));

// genuine ctors still construct
t("Map", () => new Map());
t("Set", () => new Set());
t("Promise", () => new Promise(() => {}));
t("Boolean", () => new Boolean(false));
t("String", () => new String("s"));
t("Number", () => new Number(1));
t("Array", () => new Array(2));
t("Date", () => new Date(0));
t("Error", () => new Error("m"));
t("RegExp", () => new RegExp("a"));
t("ArrayBuffer", () => new ArrayBuffer(4));
t("Uint8Array", () => new Uint8Array(4));
t("WeakMap", () => new WeakMap());
t("WeakSet", () => new WeakSet());

// the [[Construct]] result law: a ctor whose native returns a
// non-object yields the fresh instance (node: [object Object])
t("clearTimeout", () => new clearTimeout());
t("clearInterval", () => new clearInterval());
t("clearImmediate", () => new clearImmediate());
