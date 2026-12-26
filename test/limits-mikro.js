// — mikro-only profile ceilings: two bounds that diverge from node BY
// DESIGN (documented in supported.md Limits). node allocates and flattens
// unbounded; mikro refuses loudly instead. No node byte-oracle exists —
// corpus-pin registers this file in DIVERGENCES and byte-pins it to
// mikro's output. Never blanket-update blindly.
const t = (f) => { try { return f(); } catch (e) { return "THROW:" + e.name; } };
console.log('ctor-200m:', t(() => new Array(200000000)));
console.log('ctor-2pow32:', t(() => new Array(4294967296)));
console.log('ctor-2.5:', t(() => new Array(2.5)));
console.log('flat-deep-infinity:', (() => { let cur = [1]; for (let i = 0; i < 5000; i++) cur = [cur]; return t(() => cur.flat(Infinity)); })());
console.log('flat-deep-4096:', (() => { let cur = [1]; for (let i = 0; i < 4096; i++) cur = [cur]; return t(() => cur.flat(Infinity)); })());
console.log('flat-deep-4097:', (() => { let cur = [1]; for (let i = 0; i < 4097; i++) cur = [cur]; return t(() => cur.flat(Infinity)); })());
