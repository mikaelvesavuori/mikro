'use strict';
// tagged templates — cooked/raw lanes, template-object identity, the
// realm's template map (spec 13.2.8.4), String.raw (spec 22.1.2.4),
// evaluation order, this-binding, invalid escapes
const tag = (s, ...v) => [s, v];
const deep = (label, v) =>
  console.log(label + ':', Array.isArray(v) ? '[' + v.map(x =>
    typeof x === 'string' ? '"' + x + '"' : JSON.stringify(x)).join(',') + ']' : v);
deep('plain', tag`a${1}b${2}c`);
deep('no-sub', tag`abc`);
deep('multi-line cook', tag`a\nb`);
deep('escape raw', tag`\u0041\x42\0`);
const [bs0] = tag`\u{110000}a`;
console.log('invalid cooked:', bs0[0] === undefined ? 'undefined' : 'WRONG');
console.log('invalid raw kept:', bs0.raw[0]);
const [b2s0] = tag`\xGG`;
console.log('xGG:', b2s0[0] === undefined ? 'undefined' : 'kept', '| raw:', b2s0.raw[0]);
const [b3s0] = tag`\8`;
console.log('octal:', b3s0[0] === undefined ? 'undefined' : 'kept', '| raw:', b3s0.raw[0]);
const [oks0] = tag`\q\8x\x`;
console.log('identity raw:', oks0.raw[0], '| cooked:', oks0[0]);
// identity: per source site, process-realm caching
function f() { return tag`p${1}q`; }
console.log('same-site dedup:', f() === f());
const other = (s, ...v) => [s, v];
console.log('cross-tag distinct:', other`p${1}q` === tag`p${1}q` ? 'SAME' : 'distinct');
console.log('same-site two tags:', tag`x${1}y` === tag`x${1}y`);
// frozen shape: elements enumerable+configurable:false, length+raw not
const [s1] = tag`g${1}h`;
console.log('gOPN:', Object.getOwnPropertyNames(s1).join(','));
console.log('d0:', JSON.stringify(Object.getOwnPropertyDescriptor(s1, '0')));
console.log('dLen:', JSON.stringify(Object.getOwnPropertyDescriptor(s1, 'length')));
console.log('dRaw:', JSON.stringify(Object.getOwnPropertyDescriptor(s1, 'raw')));
console.log('isArray:', Array.isArray(s1), s1 instanceof Array);
console.log('frozen:', Object.isFrozen(s1), Object.isFrozen(s1.raw));
console.log('raw gOPN:', Object.getOwnPropertyNames(s1.raw).join(','));
console.log('raw d0:', JSON.stringify(Object.getOwnPropertyDescriptor(s1.raw, '0')));
console.log('hasOwn:', s1.hasOwnProperty('raw'), s1.hasOwnProperty('0'));
console.log('forin:', Object.keys(s1).join(','));
console.log('spread:', [...s1].join('|'));
console.log('iterated raw:', [...s1.raw].join('|'));
// this-binding
const o = { m() { return this === o ? 'o' : (this === undefined ? 'undefined' : 'other'); } };
console.log('member this:', o.m`x`);
console.log('paren member this:', (o.m)`x`);
console.log('extracted this:', (function () { const g = o.m; return g`x` === undefined ? 'undef-this' : 'lost'; })());
console.log('seq this:', (1, o.m)`x`);
console.log('bound this:', (function () { const b = o.m.bind(o); return b`x`; })());
const plainTag = s => 'ok';
console.log('plain this:', plainTag`x`);
// evaluation order: tag before subs, subs left to right, template mint before call
{
  const ord = [];
  const t = s => { ord.push('tag'); return 'x'; };
  t`${(ord.push('a'), 'A')}${(ord.push('b'), 'B')}`;
  console.log('order:', ord.join(','));
}
// args order
{
  const t = (s, ...v) => v.join('');
  console.log('args:', t`${'x'}${'y'}`);
}
// nested templates
const inner = tag`i${7}x`;
console.log('nested:', tag`o${tag`n${1}y`}z`);
// invalid escape in interpolated content stays broken across segments
console.log('mixed bad cooked:', tag`\u{110000}${1}tail`[0] === undefined ? 'undefined' : 'kept');
// String.raw (spec 22.1.2.4)
console.log('raw tag:', String.raw`a\nb`);
console.log('raw with sub:', String.raw`a\n${1}b`);
console.log('raw two subs:', String.raw`a\n${1}\t${2}c`);
console.log('raw empty:', String.raw``);
console.log('raw obj:', String.raw({ raw: ['a', 'b'] }, 1));
console.log('raw string:', String.raw({ raw: 'string!' }));
console.log('raw missing:', (() => { try { return String.raw({}); } catch (e) { return e.constructor.name + ': ' + e.message; } })());
console.log('raw null:', (() => { try { return String.raw({ raw: null }); } catch (e) { return e.constructor.name + ': ' + e.message; } })());
console.log('raw bad shape:', String.raw({ raw: [1, null, 'x'] }, 'a', 'b'));
// substitution exception propagates
try { tag`${(() => { throw new Error('boom'); })()}`; console.log('no throw?!'); } catch (e) { console.log('sub throw:', e.message); }
// tagged template with a throwing tag
try { (() => { throw new TypeError('tagboom'); })`x`; } catch (e) { console.log('tag throw:', e.message); }
// ASI edge: a template directly after an expression is not valid — refused at parse
console.log('asi ok');
// raw object frozen from the template map
const t2 = tag`z${1}w`;
console.log('same-site frozen:', Object.isFrozen(t2), Object.isFrozen(t2.raw));
const t3 = tag`z${1}w`;
console.log('template map dedup:', t2 === t3);
// operand-position tagged templates: typeof (an UnaryExpression) may take a
// tagged template operand — `typeof tag`x`` is typeof of the call, never
// (typeof tag) + stray template
const otp = (l, v) => console.log(l + ':', v);
otp('typeof bare-tag', typeof tag`operand`);
otp('typeof paren-tag', typeof (tag`operand`));
otp('typeof member-tag', typeof String.raw`operand`);
otp('typeof bare-tag interp', typeof tag`a${1 + 1}b`);
otp('typeof bare-tag in call', [typeof tag`operand`]);
otp('typeof bare-tag in cond', typeof tag`operand` === 'object' ? 'object' : 'other');
otp('void bare-tag', typeof void tag`operand`);
otp('delete bare-tag member', typeof delete tag`operand`);
