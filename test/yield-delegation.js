/* — the yield* delegation protocol (sync), node 26-probed.
 *
 * GetIterator at the source, the next method read once per
 * delegation, the first pull passing undefined (never the outer
 * next() argument), the delegate's own result object handed out
 * with identity on intermediate yields (.value never read), the
 * value read exactly once at retirement, every abrupt delivering
 * into the body (its try/catch sees it), sequential delegations,
 * and the return/throw forwarding laws. Async generators are out of
 * this pin's scope (the yield-star tier is refused there). */

function show(label, fn) {
  try { console.log(label, '=>', JSON.stringify(fn())); }
  catch (e) { console.log(label, 'throws:', e.constructor.name); }
}
const mk = (nextImpl) => {
  const it = {};
  it[Symbol.iterator] = function() { return this; };
  it.next = nextImpl;
  return it;
};

// 1. basic delegation and the first-pull argument
{
  const args = [];
  const it = mk((x) => { args.push(x); return args.length < 3 ? { done: false, value: 'v' + args.length } : { done: true, value: 'fin' }; });
  function* g() { const v = yield * it; return 'body got ' + v; }
  const i = g();
  i.next('ignored');
  i.next('passed');
  console.log('pull args:', JSON.stringify(args));
  show('retire', () => i.next());
}

// 2. intermediate results: identity + .value never read
{
  const resObj = { done: false, value: 'id' };
  const it = mk(() => resObj);
  function* g() { yield * it; }
  const r = g().next();
  console.log('identity:', r === resObj);
}
{
  let reads = 0;
  const it = mk(() => ({ done: false, get value() { reads++; return 'x'; } }));
  function* g() { yield * it; }
  g().next();
  console.log('value reads on intermediate pull:', reads);
}

// 3. retirement reads .value exactly once
{
  let reads = 0;
  const it = mk(() => ({ done: true, get value() { reads++; return 'end'; } }));
  function* g() { const v = yield * it; return 'got ' + v; }
  show('retire once', () => g().next());
  console.log('value reads at retirement:', reads);
}

// 4. poisoned done/value getters land in the body's catch
{
  const it = mk(() => ({ get done() { throw new Error('done boom'); }, get value() { return 'v'; } }));
  function* g() {
    try { yield * it; return 'no catch'; }
    catch (e) { return 'body caught: ' + e.message; }
  }
  show('done getter', () => g().next());
}
{
  const it = mk(() => ({ done: true, get value() { throw new Error('value boom'); } }));
  function* g() {
    try { yield * it; return 'no catch'; }
    catch (e) { return 'body caught: ' + e.message; }
  }
  show('value getter at retire', () => g().next());
}

// 5. next() throwing delivers into the body; body completes
{
  const it = mk(() => { throw new Error('next boom'); });
  function* g() {
    try { yield * it; return 'no catch'; }
    catch (e) { return 'caught: ' + e.message; }
  }
  show('next throws', () => g().next());
}

// 6. primitive result from next() is a catchable TypeError
{
  const it = mk(() => 8);
  function* g() {
    try { yield * it; return 'no catch'; }
    catch (e) { return 'caught: ' + e.constructor.name; }
  }
  show('primitive result', () => g().next());
}

// 7. sequential delegations in one body
{
  function* src() { yield 1; yield 2; }
  function* g() {
    const a = yield * src();
    const b = yield * src();
    return [a, b].join(',');
  }
  show('sequential', () => {
    const i = g();
    for (;;) { const r = i.next(); if (r.done) return r.value; }
  });
}

// 8. .next read once per delegation even when the getter is poisoned
{
  const it = {};
  it[Symbol.iterator] = function() { return this; };
  let reads = 0;
  Object.defineProperty(it, 'next', {
    get() { reads++; return () => ({ done: false, value: 'v' + reads }); }
  });
  function* g() { yield * it; }
  const i = g();
  i.next();
  i.next();
  i.next(7);
  console.log('next getter reads:', reads);
}

// 9. return() forwarding: no method -> pending return value wins
{
  const it = mk(() => ({ done: false, value: 'a' }));
  delete it.return;
  function* g() { yield * it; }
  const i = g();
  i.next();
  show('no return method', () => i.return('fin'));
}
// 10. return() forwarding: done:true -> delegate's value, finally sees it
{
  const it = mk(() => ({ done: false, value: 'a' }));
  it.return = (v) => ({ done: true, value: 'delegatefin' });
  function* g() {
    try { yield * it; } finally { console.log('finally ran'); }
  }
  const i = g();
  i.next();
  show('ret done:true', () => i.return('pending'));
}
// 11. return() forwarding: done:false -> pipes out with identity
{
  const resObj = { done: false, value: 'rt' };
  const it = mk(() => ({ done: false, value: 'a' }));
  it.return = () => resObj;
  function* g() { yield * it; }
  const i = g();
  i.next();
  show('ret done:false', () => i.return('x'));
}
// 12. return() from delegate throws -> body catches, fall-off wins
{
  const it = mk(() => ({ done: false, value: 'a' }));
  it.return = () => { throw new Error('return boom'); };
  function* g() {
    try { yield * it; } catch (e) { console.log('body caught:', e.message); }
  }
  const i = g();
  i.next();
  show('ret throw caught', () => i.return('x'));
}
// 13. throw() forwarding: no throw method -> close runs, then TypeError
{
  const log = [];
  const it = mk(() => ({ done: false, value: 'a' }));
  delete it.throw;
  it.return = (v) => { log.push('closed:' + String(v)); return { done: true, value: 'closed' }; };
  function* g() {
    try { yield * it; } catch (e) { return 'body caught: ' + e.constructor.name; }
  }
  const i = g();
  i.next();
  show('throw missing', () => i.throw(new Error('plug')));
  console.log('close log:', JSON.stringify(log));
}
// 14. throw() forwarding: delegate.throw done:true -> body resumes
{
  const it = mk(() => ({ done: false, value: 'a' }));
  it.throw = (e) => ({ done: true, value: 'plugged:' + e.message });
  function* g() { const v = yield * it; return 'body got ' + v; }
  const i = g();
  i.next();
  show('throw plugs', () => i.throw(new Error('plug')));
}
// 15. yield* attains the delegate's value at natural retirement
{
  const it = mk(() => ({ done: true, value: 1111 }));
  function* g() { const v = yield * it; return 'v:' + v; }
  show('retirement value', () => g().next());
}
// 16. done:true with no value -> undefined, falsy is not done
{
  const it = mk(() => ({ done: false }));
  function* g() { yield * it; }
  const r = g().next();
  console.log('bare done:false =>', JSON.stringify(r), r.value);
}
