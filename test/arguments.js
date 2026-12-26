// the strict arguments cube: length + poisoned callee are own, readable,
// gOPN-visible — and never enumerated (Node-strict truth)
function argsCube(a, b) { return arguments; }
const CUBE = argsCube("x", "y");
console.log("cube keys:", JSON.stringify(Object.keys(CUBE)));
console.log("cube values:", JSON.stringify(Object.values(CUBE)));
console.log("cube entries:", JSON.stringify(Object.entries(CUBE)));
console.log("cube gOPN:", JSON.stringify(Object.getOwnPropertyNames(CUBE)));
console.log("cube spread:", JSON.stringify({ ...CUBE }));
console.log("cube assign:", JSON.stringify(Object.assign({}, CUBE)));
console.log("cube json:", JSON.stringify(CUBE));
console.log("cube length:", CUBE.length);
console.log("cube poisoned:", (() => { try { CUBE.callee; return "no throw: WRONG"; } catch (e) { return e.name; } })());
console.log("cube desc:", (() => { const d = Object.getOwnPropertyDescriptor(CUBE, "callee"); return typeof d.get + " " + typeof d.set + " " + d.enumerable; })());

// a regex at an interpolation head opens a regex, never division
const reHead = (a = `${/[)]/.source}`) => a;
console.log("interp regex:", reHead());
const reHead2 = (a = `${1}${/=>/.source}`) => a;
console.log("interp regex 2:", reHead2());
