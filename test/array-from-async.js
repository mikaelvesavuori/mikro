'use strict';
/* Array.fromAsync — the ES2026 profile pin. Byte-pinned. */
(async () => {
  async function* gen() { yield 1; yield 2; yield 3; }
  console.log('async-gen:', JSON.stringify(await Array.fromAsync(gen())));

  async function* g2() { yield Promise.resolve('p'); yield 'plain'; }
  console.log('awaited:', JSON.stringify(await Array.fromAsync(g2())));
  console.log('sync:', JSON.stringify(await Array.fromAsync([Promise.resolve('x'), 'y'])));
  console.log('array-like:', JSON.stringify(await Array.fromAsync({ length: 2, 0: Promise.resolve('a'), 1: 'b' })));
  console.log('holes:', JSON.stringify(await Array.fromAsync({ length: 3, 1: 'mid' })));

  const ctx = { tag: 'CTX' };
  console.log('mapper:', JSON.stringify(await Array.fromAsync(gen(), function (v, k) { return this.tag + v + '@' + k; }, ctx)));
  console.log('mapper-await:', JSON.stringify(await Array.fromAsync(gen(), v => Promise.resolve(v * 10))));

  function Custom() { return { tag: 'custom' }; }
  const r = await Array.fromAsync.call(Custom, gen());
  console.log('ctor-this:', typeof r + ':' + r.tag);
  function Len(n) { this.seen = n; }
  const r2 = await Array.fromAsync.call(Len, { length: 2, 0: 'x', 1: 'y' });
  console.log('ctor-length:', r2.seen);

  console.log('name:', Array.fromAsync.name);
  console.log('clamp-neg:', JSON.stringify(await Array.fromAsync({ length: -3 })));
  console.log('clamp-nan:', JSON.stringify(await Array.fromAsync({ length: NaN })));
  console.log('clamp-inf:', await Array.fromAsync({ length: Infinity }).then(() => 'no-throw', e => e.constructor.name));
  console.log('mapper-not-fn:', await Array.fromAsync(gen(), 42).then(() => 'no', e => e.constructor.name));

  const bad = { next: 1 };
  bad[Symbol.asyncIterator] = function () { return 42; };
  console.log('iter-not-obj:', await Array.fromAsync(bad).then(() => 'no', e => e.constructor.name));

  const badNext = {};
  badNext[Symbol.asyncIterator] = function () { return this; };
  badNext.next = function () { return Promise.resolve(42); };
  console.log('next-non-obj:', await Array.fromAsync(badNext).then(() => 'no', e => e.constructor.name));

  let dclosed = 0;
  const doneThrow = {
    next() { return Promise.resolve({ get done() { throw new Error('doneboom'); }, value: 1 }); },
    return() { dclosed++; return Promise.resolve({ done: true }); },
  };
  doneThrow[Symbol.asyncIterator] = function () { return this; };
  console.log('done-throw:', await Array.fromAsync(doneThrow).then(() => 'no', e => e.message), 'closed:', dclosed);

  let vclosed = 0;
  const valueThrow = {
    next() { return Promise.resolve({ done: false, get value() { throw new Error('valueboom'); } }); },
    return() { vclosed++; return Promise.resolve({ done: true }); },
  };
  valueThrow[Symbol.asyncIterator] = function () { return this; };
  console.log('value-throw:', await Array.fromAsync(valueThrow).then(() => 'no', e => e.message), 'closed:', vclosed);

  let nclosed = 0;
  const nextThrow = {
    calls: 0,
    next() { this.calls++; if (this.calls === 2) throw new Error('nextboom'); return Promise.resolve({ value: this.calls, done: false }); },
    return() { nclosed++; return Promise.resolve({ done: true }); },
  };
  nextThrow[Symbol.asyncIterator] = function () { return this; };
  console.log('next-throw:', await Array.fromAsync(nextThrow).then(() => 'no', e => e.message), 'closed:', nclosed);

  let mclosed = 0;
  const mg = (async function*() { try { yield 1; yield 2; } finally { mclosed++; } })();
  console.log('mapper-throw:', await Array.fromAsync(mg, () => { throw new Error('mapboom'); }).then(() => 'no', e => e.message), 'closed:', mclosed);

  let rclosed = 0;
  const rg = (async function*() { try { yield 1; yield 2; } finally { rclosed++; } })();
  console.log('mapper-reject:', await Array.fromAsync(rg, () => Promise.reject(new Error('preject'))).then(() => 'no', e => e.message), 'closed:', rclosed);

  // sync-record abrupt: the user's return() fires twice (the
  // %AsyncFromSyncIterator% wrapper's IteratorClose + fromAsync's
  // AsyncIteratorClose) — node-true, probed
  let sclosed = 0;
  const sit = {
    i: 0,
    next() { this.i++; if (this.i === 1) return { done: false, value: 'a' }; throw new Error('syncboom'); },
    return() { sclosed++; return { done: true }; },
  };
  sit[Symbol.iterator] = function () { return this; };
  console.log('sync-throw:', await Array.fromAsync(sit).then(() => 'no', e => e.message), 'closed:', sclosed);

  let retUnused = 0;
  const normal = {
    calls: 0,
    next() { this.calls++; if (this.calls > 2) return Promise.resolve({ done: true, value: undefined }); return Promise.resolve({ done: false, value: this.calls }); },
    return() { retUnused++; return Promise.resolve({ done: true }); },
  };
  normal[Symbol.asyncIterator] = function () { return this; };
  console.log('normal:', JSON.stringify(await Array.fromAsync(normal)), 'ret:', retUnused);

  const both = {
    [Symbol.asyncIterator]: async function*() { yield 'A'; },
    [Symbol.iterator]: function*() { yield 'S'; },
  };
  console.log('async-wins:', JSON.stringify(await Array.fromAsync(both)));

  function ZeroCtor(n) { this.len = n; }
  const rz = await Array.fromAsync.call(ZeroCtor, { length: 0 });
  console.log('ctor-zero:', rz.len);
})().then(() => console.log('fromAsync: ok'));
