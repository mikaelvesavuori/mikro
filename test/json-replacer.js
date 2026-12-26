'use strict'
/* the JSON.parse reviver + JSON.stringify replacer tier, node-generated
 * pins */
console.log('rev-basic:', JSON.stringify(JSON.parse('{"a":{"b":{"c":3}}}', function(k, v) { return (k === 'b') ? 'BANG' : v; })));
console.log('rev-delete:', JSON.stringify(JSON.parse('{"a":1,"b":2}', function(k, v) { return k === 'b' ? undefined : v; })));
var arr = JSON.parse('[1,2,3]', function(k, v) { return k === '1' ? undefined : v; });
console.log('rev-array-hole:', arr.length, arr[0], arr[1], arr[2], 1 in arr);
console.log('rev-root-holder:', (function() { var last; JSON.parse('{"a":1}', function(k, v) { last = [keyType(k), typeof this, this[k] === v]; return v; }); return last.join('|'); })());
function keyType(k) { return k === '' ? 'root' : k; }
console.log('rev-proto-chain:', Object.getPrototypeOf(JSON.parse('{}')) === Object.prototype, JSON.parse('{}').constructor === Object);
console.log('stringify-basic:', JSON.stringify({ a: 1, b: 2 }, function(k, v) { return k === 'b' ? undefined : v; }));
console.log('stringify-array-undefined:', JSON.stringify([1, 2, 3], function(k, v) { return k === '1' ? undefined : v; }));
console.log('repl-order:', JSON.stringify({ outer: { inner: 1 } }, function(k, v) { return v; }));
console.log('tojson-before-replacer:', JSON.stringify({ x: { toJSON: function(k) { return { via: 'toJSON', key: k }; } } }, function(k, v) { console.log('k', k); return v; }));
console.log('replacer-this-is-parent:', (function() { var seen; JSON.stringify({ p: { leaf: 7 } }, function(k, v) { if (k === 'leaf') seen = this.p === undefined ? 'wrong' : (this.leaf === v ? 'same' : 'diff'); return v; }); return seen; })());
console.log('proplist-order:', JSON.stringify({ a: 1, b: 2, c: 3 }, ['c', 'a', 'a', 'nope', 0]));
console.log('proplist-numbers:', JSON.stringify({ 0: 'zero', 1: 'one', a: 'A' }, [1, 0]));
console.log('proplist-num-object:', JSON.stringify({ 10: 'ten', toString: 'ts', valueOf: 'vo' }, [new Number(10), new Number('toString')]));
console.log('wrapper-override:', JSON.stringify({ k: (function() { var s = new String('slot'); s.toString = function() { return 'override'; }; return s; })() }));
console.log('wrapper-num-override:', JSON.stringify({ k: (function() { var n = new Number(5); n.valueOf = function() { return 42; }; return n; })() }));
console.log('deleted-midway:', JSON.stringify({ get a() { delete this.b; return 1; }, b: 2 }, function(k, v) { return k === 'b' ? '<replaced>' : v; }));
console.log('replacer-throws:', (function() { try { JSON.stringify({ a: 1 }, function() { throw new RangeError('aboom'); }); return 'nothrow'; } catch (e) { return e.constructor.name; } })());
console.log('reviver-throws:', (function() { try { JSON.parse('{"a":1}', function() { throw new TypeError('rboom'); }); return 'nothrow'; } catch (e) { return e.constructor.name; } })());
console.log('circular-ctor:', (function() { var o = { s: null }; o.s = o; try { JSON.stringify(o); return 'nothrow'; } catch (e) { return e.constructor.name; } })());
console.log('control-char:', (function() { try { JSON.parse('"\u0008"'); return 'nothrow'; } catch (e) { return e.constructor.name; } })());
console.log('parse-no-arg:', (function() { try { JSON.parse(); return 'nothrow'; } catch (e) { return e.constructor.name; } })());
console.log('pretty-repl:', JSON.stringify({ a: { b: [1, 2] } }, function(k, v) { return v; }, 2));
console.log('space-wrapper:', JSON.stringify({ a: [1] }, null, new Number(3)));
console.log('space-override:', (function() { var s = new String('xxx'); s.toString = function() { return 'ab'; }; return JSON.stringify({ a: [1] }, null, s); })());
