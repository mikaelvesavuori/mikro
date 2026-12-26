'use strict';
/* Species machinery — the
 * shipped-carrier tier: ArraySpeciesCreate / SpeciesConstructor /
 * TypedArraySpeciesCreate reached through the plain-instance
 * `.constructor` pattern (no subclass syntax — the `class X extends
 * Array` fence stays profile law), the @@species identity accessors on
 * the ctors and the abstract %TypedArray% intrinsic, and the for-in
 * law over retargeted chains (ta receivers skip canonical-index keys
 * below, own shadows proto, enumerable proto keys still enumerate).
 * Byte-pinned vs Node 26 (corpus discipline). */
// species machinery — plain-instance-ctor pattern (the fence stays)
const t = (n, fn) => { try { console.log(n + ':', fn()); } catch (e) { console.log(n + ':', e.constructor.name); } };

// --- Array species via plain-instance .constructor ---
t('arr slice species', () => {
  const a = [1, 2, 3, 4];
  const out = ['x', 'y'];
  let calls = 0;
  a.constructor = { [Symbol.species]: function (len) { calls++; return out; } };
  const r = a.slice(1, 3);
  return r === out && calls === 1;
});
t('arr map species', () => {
  const a = [1, 2];
  const out = ['m'];
  a.constructor = { [Symbol.species]: () => out };
  return a.map((x) => x * 2) === out;
});
t('arr filter species', () => {
  const a = [1, 2];
  const out = ['f'];
  a.constructor = { [Symbol.species]: () => out };
  return a.filter(() => true) === out;
});
t('arr splice species', () => {
  const a = [1, 2, 3];
  const out = ['s', 's', 's'];
  a.constructor = { [Symbol.species]: () => out };
  return a.splice(0, 1) === out;
});
t('arr slice species undefined -> default', () => {
  const a = [1, 2, 3];
  a.constructor = { [Symbol.species]: undefined };
  const r = a.slice(0, 2);
  return Array.isArray(r) && r.length === 2 && r[0] === 1 && r[1] === 2;
});
t('arr slice species null -> default', () => {
  const a = [1, 2, 3];
  a.constructor = { [Symbol.species]: null };
  const r = a.slice();
  return Array.isArray(r) && r.length === 3;
});
t('arr slice species ctor-null', () => {
  const a = [1];
  a.constructor = null;
  return a.slice();
});
t('arr slice species ctor-42', () => {
  const a = [1];
  a.constructor = 42;
  return a.slice();
});
t('arr slice species 42', () => {
  const a = [1];
  a.constructor = { [Symbol.species]: 42 };
  return a.slice();
});
t('arr slice species poisoned', () => {
  const a = [1, 2];
  a.constructor = { [Symbol.species]: { get() { throw new RangeError('species boom'); } } };
  return a.slice(0, 1);
});
t('arr slice species args', () => {
  const a = [1, 2, 3, 4, 5];
  let seenLen = -1, seenNewTarget = null;
  a.constructor = { [Symbol.species]: function (len) { seenLen = len; return ['z']; } };
  a.slice(1, 4);
  return seenLen === 3;
});
t('arr toSorted ignores species', () => {
  const a = [3, 1, 2];
  a.constructor = { [Symbol.species]: () => ['poisoned'] };
  return a.toSorted((x, y) => x - y).join(',');
});
t('arr with ignores species', () => {
  const a = [3, 1, 2];
  a.constructor = { [Symbol.species]: () => ['poisoned'] };
  return a.with(0, 9).join(',');
});
// --- TypedArray species via instance override ---
t('ta filter species int32', () => {
  const src = new Uint8Array([1, 2, 3, 4]);
  src.constructor = { [Symbol.species]: Int32Array };
  const r = src.filter(() => true);
  return r.constructor === Int32Array && r[0] === 1;
});
t('ta map species kind-switch', () => {
  const src = new Int16Array([7, 8]);
  src.constructor = { [Symbol.species]: Float64Array };
  return src.map((x) => x * 2).constructor === Float64Array;
});
t('ta slice species custom-ctor', () => {
  const src = new Uint8Array([9, 8, 7]);
  const out = new Int8Array(3);
  src.constructor = { [Symbol.species]: () => out };
  return src.slice() === out;
});
t('ta subarray species custom-ctor', () => {
  const src = new Uint8Array([9, 8, 7]);
  const out = new Int8Array(3);
  src.constructor = { [Symbol.species]: () => out };
  return src.subarray() === out;
});
t('ta filter species undef -> default', () => {
  const src = new Uint8Array([1, 2]);
  src.constructor = { [Symbol.species]: undefined };
  return src.filter(() => true).constructor === Uint8Array;
});
t('ta toSorted ignores species', () => {
  const src = new Uint8Array([3, 1, 2]);
  src.constructor = { [Symbol.species]: () => { throw new Error('nope'); } };
  return src.toSorted((x, y) => x - y).join(',');
});
t('ta with ignores species', () => {
  const src = new Uint8Array([3, 1, 2]);
  src.constructor = { [Symbol.species]: () => { throw new Error('nope'); } };
  return src.with(0, 9).join(',');
});
// --- ArrayBuffer slice species ---
t('ab slice species bigger', () => {
  const ab = new ArrayBuffer(4);
  ab.constructor = { [Symbol.species]: (n) => new ArrayBuffer(n + 8) };
  return ab.slice(0, 2).byteLength;
});
t('ab slice species same-receiver', () => {
  const ab = new ArrayBuffer(4);
  ab.constructor = { [Symbol.species]: () => ab };
  return ab.slice(0, 2);
});
t('ab slice species too-small', () => {
  const ab = new ArrayBuffer(8);
  ab.constructor = { [Symbol.species]: () => new ArrayBuffer(2) };
  return ab.slice(0, 4);
});
// --- @@species identity faces ---
console.log('Array species own:', Object.prototype.hasOwnProperty.call(Array, Symbol.species));
console.log('Map species own:', Object.prototype.hasOwnProperty.call(Map, Symbol.species));
console.log('Set species own:', Object.prototype.hasOwnProperty.call(Set, Symbol.species));
console.log('RegExp species own:', Object.prototype.hasOwnProperty.call(RegExp, Symbol.species));
console.log('AB species own:', Object.prototype.hasOwnProperty.call(ArrayBuffer, Symbol.species));
console.log('Promise species own:', Object.prototype.hasOwnProperty.call(Promise, Symbol.species));
console.log('Int8Array species own:', Object.prototype.hasOwnProperty.call(Int8Array, Symbol.species));
console.log('Int8Array species is Int8Array:', Int8Array[Symbol.species] === Int8Array);
console.log('Uint8Array species is Uint8Array:', Uint8Array[Symbol.species] === Uint8Array);
console.log('intrinsic species is intrinsic:', Object.getPrototypeOf(Int8Array)[Symbol.species] === Object.getPrototypeOf(Int8Array));
console.log('Promise species is Promise:', Promise[Symbol.species] === Promise);
// --- for-in law ---
t('for-in plain array+proto', () => {
  const a = [1, 2];
  Object.setPrototypeOf(a, { 0: 'p0', 1: 'p1', extra: 'e' });
  const seen = [];
  for (const k in a) seen.push(k);
  return seen.join(',');
});
t('for-in TA + proto canonical keys', () => {
  const ta = new Uint8Array([7, 8]);
  Object.setPrototypeOf(ta, { 0: 'p0', 1: 'p1', 5: 'p5', extra: 'e' });
  const seen = [];
  for (const k in ta) seen.push(k);
  return seen.join(',');
});
t('for-in map + proto enum key', () => {
  const m = new Map([['a', 1]]);
  Object.setPrototypeOf(m, { tagged: 'yes' });
  const seen = [];
  for (const k in m) seen.push(k);
  return seen.join(',');
});
t('map proto symbol read', () => {
  const m = new Map();
  const sym = Symbol('probe');
  Object.setPrototypeOf(m, { [sym]: 'via-proto' });
  return m[sym];
});
t('set proto index read', () => {
  const s = new Set();
  Object.setPrototypeOf(s, { 0: 'zero', 3: 'three' });
  return s[0] + ',' + s[3];
});
t('map proto null-throws-read', () => {
  const m = new Map();
  Object.setPrototypeOf(m, null);
  return m.size;
});
