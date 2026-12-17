'use strict';
// — spec §27.6.3.5 AsyncGeneratorEnqueue: a bad `this` never
// throws synchronously — the returned promise rejects with a fresh
// TypeError; §27.5.3/§27.6.3.8: @@iterator/@@asyncIterator return the
// receiver unconditionally.
const p = Object.getPrototypeOf(async function*(){}).prototype;
const sp = Object.getPrototypeOf(function*(){}).prototype;
(async () => {
  for (const m of ['next', 'return', 'throw']) {
    for (const bad of [null, undefined, {}, 42, 'x', function(){}]) {
      try {
        const r = p[m].call(bad);
        await r.then(
          () => console.log(String(bad), m, 'fulfilled?!'),
          e => console.log(String(bad), m, 'rejected:', e.constructor.name));
      } catch (e) {
        console.log(String(bad), m, 'threw sync:', e.constructor.name);
      }
    }
  }
  console.log('asyncIter bad:', p[Symbol.asyncIterator].call(null) === null ? 'null-returned' : 'weird');
  console.log('genIter bad:', sp[Symbol.iterator].call(42) === 42 ? '42-returned' : 'weird');
  console.log('genIter null:', sp[Symbol.iterator].call(null) === null ? 'null-returned' : 'weird');
})();
