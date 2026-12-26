'use strict'
/* the ES2025 Iterator helpers — node-generated pins.
 * NOTE: the vendored test262 carries Iterator-helper rows (vendored the stage surface);
 * rows; evidence = node 26 byte-probes + this corpus pin. */
var log = [];
function p(l, v) { log.push(l + ': ' + String(v)); }
function t(l, fn) { try { p(l, fn()); } catch (e) { p(l, 'threw ' + e.constructor.name + ': ' + e.message); } }

/* surface */
p('typeof Iterator', typeof Iterator);
p('typeof Iterator.from', typeof Iterator.from);
p('proto names', Object.getOwnPropertyNames(Iterator.prototype).join(','));
p('proto symbols', Object.getOwnPropertySymbols(Iterator.prototype).map(String).join(','));
p('tag', Iterator.prototype[Symbol.toStringTag]);
p('helper tag', Iterator.from([1]).map(function(x) { return x; })[Symbol.toStringTag]);
p('helper instanceof Iterator', Iterator.from([1]).map(function(x) { return x; }) instanceof Iterator);
p('gen instanceof Iterator', (function*(){})() instanceof Iterator);
p('arr iter instanceof Iterator', [].values() instanceof Iterator);
p('wrap instanceof Iterator', Iterator.from({ next: function() { return { done: true }; } }) instanceof Iterator);
p('map instanceof Iterator', Iterator.from([1]).map(function(x){ return x; }) instanceof Iterator);
p('Iterator.prototype[Symbol.iterator] returns this', (function() { var it = Iterator.from([9]); return Iterator.prototype[Symbol.iterator].call(it) === it; })());
p('dispose on proto', typeof Iterator.prototype[Symbol.dispose]);

/* from() */
p('from array', [...Iterator.from([1, 2, 3])].join(','));
p('from string code units', [...Iterator.from('abc')].join(','));
p('from Map keys', [...Iterator.from(new Map([[1, 'a'], [2, 'b']]).keys())].join(','));
p('from helper identity', (function() { var w = Iterator.from([1, 2]); return Iterator.from(w) === w; })());
p('from family iterator identity', (function() { var i = [1, 2].values(); return Iterator.from(i) === i; })());
p('from generator identity', (function() { var g = function*() { yield 1; }; var gi = g(); return Iterator.from(gi) === gi; })());
p('from set iter identity', (function() { var i = new Set([1]).values(); return Iterator.from(i) === i; })());
t('from()', () => Iterator.from());
t('from(undefined)', () => Iterator.from(undefined));
t('from(42)', () => Iterator.from(42));
t('from(true)', () => Iterator.from(true));
t('from(null)', () => Iterator.from(null));
p('from {} is wrapper', typeof Iterator.from({}) + '|' + typeof Iterator.from({}).next);
p('from next-only drains', (function() { var i = 0; var it = Iterator.from({ next: function() { i++; return i < 3 ? { value: i * 10, done: false } : { value: undefined, done: true }; } }); return [...it].join(','); })());
p('from @@iterator generator = identity', (function() { var gen = (function*() { yield 'g'; })(); var o = { [Symbol.iterator]: function() { return gen; } }; return Iterator.from(o) === gen; })());
t('from {@@iterator: 42}', () => { try { Iterator.from({ [Symbol.iterator]: 42 }); } catch (e) { return e.constructor.name; } });
t('from {@@iterator returns 42}', () => { try { Iterator.from({ [Symbol.iterator]: function() { return 42; } }); } catch (e) { return e.constructor.name; } });
t('from {next: "x"} drains', () => { try { var it = Iterator.from({ next: 'x' }); it.next(); } catch (e) { return e.constructor.name; } });

/* map / filter */
p('map x10', [...Iterator.from([1, 2]).map(function(x) { return x * 10; })].join(','));
p('map idx args', (function() { var s = []; [...Iterator.from(['a', 'b']).map(function(v, i) { s.push(i); return v; })]; return s.join(','); })());
p('map this=undefined', (function() { var t2 = 'unset'; [...Iterator.from([1]).map(function() { t2 = this; return 1; })]; return String(t2); })());
t('map cb not callable', () => Iterator.from([1]).map(42));
p('filter evens', [...Iterator.from([1, 2, 3, 4]).filter(function(x) { return x % 2 === 0; })].join(','));
p('filter counter counts all', (function() { var s = []; [...Iterator.from([1, 2, 3, 4]).filter(function(v, i) { s.push(i); return v % 2 === 0; })]; return s.join(','); })());
p('bad cb closes source', (function() { var c = 0; var src = { next: function() { return { value: 1, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; try { Iterator.prototype.map.call(src, 42); return 'no error'; } catch (e) { return e.constructor.name + '|' + c; } })());
p('cb throw closes source', (function() { var c = 0; var src = { next: function() { return { value: 1, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; var it = Iterator.prototype.map.call(src, function() { throw new RangeError('boom'); }); try { it.next(); } catch (e) { return e.message + '|' + c; } })());

/* take / drop */
p('take 2', [...Iterator.from([1, 2, 3, 4]).take(2)].join(','));
p('take 0 (source never steps)', (function() { var n = 0; var src = { next: function() { n++; return { value: n, done: false }; } }; var it = Iterator.prototype.take.call(src, 0); var r = it.next(); return r.done + '|' + n; })());
p('take 2.9 truncates', [...Iterator.from([1, 2, 3, 4]).take(2.9)].join(','));
p('take Infinity', [...Iterator.from([1, 2]).take(Infinity)].join(','));
t('take NaN', () => Iterator.from([1]).take(NaN));
t('take -1', () => Iterator.from([1]).take(-1));
t('take string x', () => Iterator.from([1]).take('x'));
p('drop 2', [...Iterator.from([1, 2, 3, 4]).drop(2)].join(','));
p('drop all', [...Iterator.from([1, 2]).drop(99)].join(','));
p('drop Infinity', [...Iterator.from([1, 2]).drop(Infinity)].join(','));
p('take NaN closes source', (function() { var c = 0; var src = { next: function() { return { value: 1, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; try { Iterator.prototype.take.call(src, NaN); } catch (e) {} return c; })());

/* flatMap */
p('flatMap flatten', [...Iterator.from([1, 2]).flatMap(function(x) { return [x, x * 10]; })].join(','));
p('flatMap generator sub', [...Iterator.from([1, 2]).flatMap(function(x) { var i = 0; return { [Symbol.iterator]: function() { return { next: function() { i++; return i < 2 ? { value: x * 100 + i, done: false } : { value: undefined, done: true }; } }; } }; })].join(','));
p('flatMap array-iter sub', [...Iterator.from([1]).flatMap(function(v) { return [v, v + 1][Symbol.iterator](); })].join(','));
p('flatMap next-only sub', [...Iterator.from([1]).flatMap(function(v) { var i = 0; return { next: function() { i++; return i < 2 ? { value: v + i, done: false } : { value: undefined, done: true }; } }; })].join(','));
t('flatMap number sub', () => { var it = Iterator.from([1]).flatMap(function() { return 42; }); return it.next(); });
t('flatMap plain-object sub', () => { var it = Iterator.from([1]).flatMap(function() { return {}; }); return it.next(); });
p('flatMap closes both on return', (function() { var cl = []; var src = { next: (function() { var i = 0; return function() { i++; return i < 99 ? { value: i, done: false } : { value: undefined, done: true }; }; })(), return: function() { cl.push('src'); return { value: undefined, done: true }; } }; var it = Iterator.prototype.flatMap.call(src, function() { return { [Symbol.iterator]: function() { var j = 0; return { next: function() { j++; return j < 99 ? { value: 's' + j, done: false } : { value: undefined, done: true }; }, return: function() { cl.push('sub'); return { value: undefined, done: true }; } }; } }; }); it.next(); it.return('x'); return cl.join('|'); })());

/* terminals */
p('toArray', Iterator.from([1, 2, 3]).toArray().join(','));
p('forEach sum', (function() { var s = 0; Iterator.from([1, 2, 3]).forEach(function(v) { s += v; }); return s; })());
p('forEach idx', (function() { var s = []; Iterator.from(['a', 'b']).forEach(function(v, i) { s.push(i); }); return s.join(','); })());
p('some true', Iterator.from([1, 2, 3]).some(function(v) { return v > 2; }));
p('some false', Iterator.from([1, 2, 3]).some(function(v) { return v > 9; }));
p('every true', Iterator.from([1, 2, 3]).every(function(v) { return v < 9; }));
p('every false', Iterator.from([1, 2, 3]).every(function(v) { return v < 3; }));
p('find hit', Iterator.from([1, 5, 3]).find(function(v) { return v > 2; }));
p('find miss', Iterator.from([1, 5, 3]).find(function(v) { return v > 9; }));
p('reduce with init', Iterator.from([1, 2]).reduce(function(a, b) { return a + b; }, 100));
p('reduce no init', Iterator.from([1, 2]).reduce(function(a, b) { return a + b; }));
t('reduce empty no init', () => Iterator.from([]).reduce(function(a, b) { return a + b; }));
p('reduce idx seq no init', (function() { var s = []; Iterator.from(['a', 'b', 'c']).reduce(function(a, b, i) { s.push(i); return a + b; }); return s.join(','); })());
p('reduce idx seq with init', (function() { var s = []; Iterator.from(['a', 'b']).reduce(function(a, b, i) { s.push(i); return a + b; }, 'I'); return s.join(','); })());
p('natural end never closes', (function() { var c = 0; var n = 0; var src = { next: function() { n++; return n < 2 ? { value: n, done: false } : { value: undefined, done: true }; }, return: function() { c++; return { value: undefined, done: true }; } }; Iterator.prototype.forEach.call(src, function() {}); return c; })());
p('some early exit closes', (function() { var c = 0; var src = { next: function() { return { value: 5, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; var r = Iterator.prototype.some.call(src, function() { return true; }); return r + '|' + c; })());
p('every early exit closes', (function() { var c = 0; var src = { next: function() { return { value: 5, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; var r = Iterator.prototype.every.call(src, function() { return false; }); return r + '|' + c; })());
p('find early exit closes', (function() { var c = 0; var src = { next: function() { return { value: 5, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; var r = Iterator.prototype.find.call(src, function() { return true; }); return r + '|' + c; })());

/* chains */
p('chain', [...Iterator.from([1, 2, 3, 4, 5, 6]).map(function(x) { return x * 2; }).filter(function(x) { return x > 6; }).take(2)].join(','));
p('take after map', [...Iterator.from([1, 2, 3]).map(function(x) { return x * 10; }).take(2)].join(','));

/* helper return() */
p('helper return pre-first-next closes source', (function() { var c = 0; var src = { next: function() { return { value: 1, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; var h = Iterator.prototype.map.call(src, function(x) { return x; }); var r = h.return('x'); return r.done + '|' + c; })());
p('helper return after done is inert', (function() { var c = 0; var src = { next: function() { return { value: 1, done: true }; }, return: function() { c++; return { value: undefined, done: true }; } }; var h = Iterator.prototype.map.call(src, function(x) { return x; }); h.toArray(); var r = h.return('x'); return r.done + '|' + c; })());
p('helper return twice', (function() { var c = 0; var src = { next: function() { return { value: 1, done: false }; }, return: function() { c++; return { value: undefined, done: true }; } }; var h = Iterator.prototype.map.call(src, function(x) { return x; }); h.return('a'); h.return('b'); return c; })());
p('helper return swallows arg', (function() { var src = { next: function() { return { value: 1, done: false }; } }; var h = Iterator.prototype.map.call(src, function(x) { return x; }); var r = h.return('SENTINEL'); return 'value' in r ? String(r.value) : 'absent'; })());

/* wrap return() */
p('wrap return no inner return', JSON.stringify(Iterator.from({ next: function() { return { done: true }; } }).return('SENTINEL')));
p('wrap return inner result raw', (function() { var it = Iterator.from({ next: function() { return { value: 1, done: false }; }, return: function() { return { value: 'inner', done: true }; } }); return JSON.stringify(it.return('SENTINEL')); })());
p('wrap return gets no arg', (function() { var got = 'unset'; var it = Iterator.from({ next: function() { return { value: 1, done: false }; }, return: function() { got = arguments.length; return { value: undefined, done: true }; } }); it.return('SENTINEL'); return got; })());

/* dispose */
p('dispose calls inner return with no arg', (function() { var got = 'unset'; var it = Iterator.from({ [Symbol.iterator]: function() { return { next: function() { return { done: true }; }, return: function() { got = arguments.length; return { value: undefined, done: true }; } }; } }); it[Symbol.dispose](); return got; })());
p('dispose on plain object (no return) is fine', String(Iterator.prototype[Symbol.dispose].call({})));

/* foreign receivers */
t('helper foreign next', () => { try { Object.getPrototypeOf(Iterator.from([1]).map(function(x){return x;})).next.call({}); } catch (e) { return e.constructor.name; } });
t('helper foreign return', () => { try { Object.getPrototypeOf(Iterator.from([1]).map(function(x){return x;})).return.call({}); } catch (e) { return e.constructor.name; } });
t('wrap foreign next', () => { try { Object.getPrototypeOf(Iterator.from({ next: function() { return { done: true }; } })).next.call({}); } catch (e) { return e.constructor.name; } });
t('wrap foreign return', () => { try { Object.getPrototypeOf(Iterator.from({ next: function() { return { done: true }; } })).return.call({}); } catch (e) { return e.constructor.name; } });

/* source-step abrupt never closes the source (node-true: map/take/drop,
 * all four abrupt kinds) */
for (const name of ['next throws', 'next non-object', 'done getter', 'value getter']) {
  p('step abrupt closes nothing: ' + name, (function() {
    var closed = 0;
    var nextImpl;
    if (name === 'next throws') nextImpl = function() { throw new Error('sboom'); };
    else if (name === 'next non-object') nextImpl = function() { return 42; };
    else if (name === 'done getter') nextImpl = function() { return { get done() { throw new Error('doneboom'); }, value: 1 }; };
    else nextImpl = function() { return { done: false, get value() { throw new Error('valueboom'); } }; };
    var src = { [Symbol.iterator]: function() { return this; }, next: nextImpl, return: function() { closed++; return { done: true }; } };
    try { Iterator.from(src).map(function(x) { return x; }).next(); return 'no-throw'; }
    catch (e) { return e.constructor.name + ' closed:' + closed; }
  })());
}
/* flatMap: sub-iterator step abrupt closes the outer source exactly once, never the sub */
p('flatMap sub abrupt closes outer src only', (function() {
  var srcClosed = 0, subClosed = 0;
  var src = { [Symbol.iterator]: function() { return this; }, i: 0, next: function() { this.i++; if (this.i === 1) return { done: false, value: 'a' }; return { done: true, value: undefined }; }, return: function() { srcClosed++; return { done: true }; } };
  var sub = { next: function() { throw new Error('sboom'); }, return: function() { subClosed++; return { done: true }; } };
  try { Iterator.from(src).flatMap(function() { return sub; }).next(); return 'no-throw'; }
  catch (e) { return e.message + ' srcClosed:' + srcClosed + ' subClosed:' + subClosed; }
})());

console.log(log.join('\n'));
