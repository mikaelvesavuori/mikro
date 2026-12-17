'use strict'
/* the ES2026 riders: Error.isError (ES2026) + RegExp.escape (ES2025) —
 * node-generated pins. NOTE: the vendored test262 carries RegExp.escape rows (vendored the ES2025 surface);
 * no rows for either (ES2025/ES2026 features); evidence = node 26
 * byte-probes + this corpus pin.
 * Pin excludes mikro's documented deviations: fn.length (undefined)
 * and the global own-key order / absent v8 legacy extras (Error's
 * captureStackTrace & friends, RegExp's input/$1-$9). */
var log = [];
function p(l, v) { log.push(l + ': ' + String(v)); }
function t(l, fn) { try { p(l, fn()); } catch (e) { p(l, 'threw ' + e.constructor.name + ': ' + e.message); } }

/* Error.isError — the internal-slot law, not a proto walk */
p('typeof Error.isError', typeof Error.isError);
class MyErr extends Error {}
p('isError matrix', [
  Error.isError(new Error('x')),
  Error.isError(new TypeError('x')),
  Error.isError(new MyErr('x')),
  Error.isError(new AggregateError([], 'x')),
  Error.isError(new RangeError('x')),
  Error.isError(new ReferenceError('x')),
].join(','));
p('isError non-errors', [
  Error.isError({ name: 'Error' }),
  Error.isError('Error'),
  Error.isError(undefined),
  Error.isError(42),
  Error.isError(true),
  Error.isError(null),
  Error.isError(Symbol('e')),
  Error.isError(new Uint8Array(1)),
  Error.isError(function() {}),
  Error.isError(Object.create(Error.prototype)),
  Error.isError(),
].join(','));
p('isError any receiver', Error.isError.call(null, new Error('x')));
p('isError thrown value', (function() { try { throw 'not an error'; } catch (e) { return Error.isError(e); } })());

/* RegExp.escape — the spec algorithm, byte-pinned */
p('typeof RegExp.escape', typeof RegExp.escape);
var corpus = [
  '', 'a', 'A', '0', '_', '1a', 'a1', 'ab', 'A B', 'hello world', ' hello',
  'hello ', '\t\n\r\v\f\b', '\x00', '\x08', '\x1f', '\x7f', ' ', '  x  ',
  'a_b', '😀', 'café', 'ad́', '-', '/', '.', '*', '\\', '[', ']', '{', '}',
  '(', ')', '|', '^', '$', '+', '?', '=', '!', ':', '<', '>', '@', '#', '%',
  '&', ',', ';', '\'', '"', '`', '~', '\u2028', '\u2029', '\u00a0', '\u202f',
  '\u1680', '\u2000', '\u200a', '\u3000', '\ufeff', '\ud800', '\udc00',
  '籂', '\\x41', 'x=y',
];
for (var i = 0; i < corpus.length; i++) {
  t('escape ' + JSON.stringify(corpus[i]), (function(s) {
    return function() { return JSON.stringify(RegExp.escape(s)); };
  })(corpus[i]));
}
p('escape non-string', [42, null, undefined, {}, [], { toString: function() { return 'a.b'; } }, Symbol('s')].map(function(i) {
  try { RegExp.escape(i); return 'no-throw'; } catch (e) { return e.constructor.name + ': ' + e.message; }
}).join(' | '));

/* functional: the escape round-trips through the constructor */
var sample = 'a.b*c?d(e)f[g]h{i}j^k$l|m\\n-o/p';
p('roundtrip test true', new RegExp(RegExp.escape(sample)).test(sample));
p('roundtrip test false', new RegExp(RegExp.escape('a.b')).test('aXb'));
var m = new RegExp('^' + RegExp.escape('10.00') + '$');
p('anchored roundtrip', m.test('10.00') + ',' + m.test('10x00'));

console.log(log.join('\n'));
