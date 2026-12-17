'use strict'
/* the ES2025 Set methods — node-generated pins.
 * NOTE: the vendored test262 carries Set-prototype ops rows (vendored the ES2025 set-methods surface);
 * set-op rows; evidence = node 26 byte-probes + this corpus pin. */
var a = new Set([1, 2, 3, NaN, -0]); var b = new Set([2, 3, 4, 0]);
console.log('union:', [...a.union(b)].join(','));
console.log('intersection a>b:', [...a.intersection(b)].join(','));
console.log('intersection b<a:', [...b.intersection(a)].join(','));
console.log('difference:', [...a.difference(b)].join(','));
console.log('symdiff:', [...a.symmetricDifference(b)].join(','));
console.log('isSubsetOf t:', a.isSubsetOf(new Set([0, 1, 2, 3, 4, NaN])));
console.log('isSubsetOf f:', a.isSubsetOf(b));
console.log('isSupersetOf t:', a.isSupersetOf(new Set([2, NaN])));
console.log('isSupersetOf f:', a.isSupersetOf(b));
console.log('isDisjointFrom t:', a.isDisjointFrom(new Set([9, 8])));
console.log('isDisjointFrom f:', a.isDisjointFrom(b));
console.log('fresh:', a.union(b) !== a, a.union(b) instanceof Set);
console.log('union order:', [...a.union(b)].join(','));
var custom = { size: 2, has: function() { return false; }, keys: function*() { yield 7; yield 8; } };
console.log('set-like union:', [...a.union(custom)].join(','));
console.log('set-like intersection:', [...a.intersection(custom)].join(','));
console.log('map-as-setlike:', [...a.union(new Map([[10, 'x']]))].join(','));
console.log('map-intersection:', [...a.intersection(new Map([[2, 'x'], [99, 'y']]))].join(','));
function t(l, fn) { try { console.log(l, '=>', fn()); } catch (e) { console.log(l, 'threw', e.constructor.name + ':', e.message); } }
t('union bad arg', () => a.union(42));
t('union no size', () => a.union({}));
t('union size NaN', () => a.union({ size: NaN, has: () => false, keys: function*(){} }));
t('union string size', () => [...a.union({ size: '2', has: () => false, keys: function*() { yield 11; } })]);
t('union no keys', () => a.union({ size: 1, has: () => true }));
t('union keys not callable', () => a.union({ size: 1, has: () => true, keys: 42 }));
t('union no has', () => a.union({ size: 1, keys: function*() { yield 12; } }));
t('union has not callable', () => a.union({ size: 1, has: 'x', keys: function*() {} }));
t('isSubsetOf shortcircuit', () => { var c = 0; console.log('  subset:', a.isSubsetOf({ size: 0, has: function() { c++; return true; }, keys: function*() {} }), 'calls:', c); });
t('isSupersetOf shortcircuit', () => { var c = 0; console.log('  superset:', a.isSupersetOf({ size: 99, has: function() { c++; return true; }, keys: function*() { c++; } }), 'calls:', c); });
t('difference custom', () => { var c = 0; var r = [...a.difference({ size: 1, has: function() { c++; return false; }, keys: function*() { c++; yield 8; } })]; return 'r=' + r.join('|') + ' calls=' + c; });
t('symdiff custom', () => { var c = 0; var r = [...a.symmetricDifference({ size: 1, has: function() { c++; return false; }, keys: function*() { c++; yield 8; } })]; return 'r=' + r.join('|') + ' calls=' + c; });
t('intersection this-smaller', () => { var c = 0; var r = [...a.intersection({ size: 99, has: function() { c++; return true; }, keys: function*() { c++; yield 1; } })]; return 'r=' + r.join('|') + ' calls=' + c; });
t('intersection other-smaller', () => { var c = 0; var r = [...a.intersection({ size: 1, has: function() { c++; return true; }, keys: function*() { c++; yield 5; } })]; return 'r=' + r.join('|') + ' calls=' + c; });
