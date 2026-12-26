'use strict'
/* the ES2026 Uint8Array base64/hex surface — node-generated pins.
 * NOTE: the vendored test262 carries ES2026 base64/hex rows (vendored the ES2026 surface);
 * rows; evidence = node 26 byte-probes + this corpus pin.
 * Pin excludes mikro's documented deviations: fn.length (undefined),
 * global own-key order, and the receiver/option value renderings
 * (mikro's m_inspect has no intrinsic branches; m_value_string uses
 * spec ToString). The subclass-of-Uint8Array loud-refusal is pinned
 * too — it is the by-profile law. */
var log = [];
function p(l, v) { log.push(l + ': ' + String(v)); }
function t(l, fn) { try { p(l, fn()); } catch (e) { p(l, 'threw ' + e.constructor.name + ': ' + e.message); } }

/* surface (presence only — arities and own-key order are the pinned deviations) */
p('typeof fromBase64', typeof Uint8Array.fromBase64);
p('typeof fromHex', typeof Uint8Array.fromHex);
p('typeof toBase64', typeof Uint8Array.prototype.toBase64);
p('typeof setFromBase64', typeof Uint8Array.prototype.setFromBase64);
p('typeof toHex', typeof Uint8Array.prototype.toHex);
p('typeof setFromHex', typeof Uint8Array.prototype.setFromHex);
p('statics not on Int8Array', typeof Int8Array.fromBase64 + ',' + typeof Int8Array.prototype.toBase64);
p('statics not on DataView', typeof DataView.prototype.toHex);
p('from/of inherited not own', Object.prototype.hasOwnProperty.call(Uint8Array, 'from'));
p('from/of still inherited', typeof Uint8Array.from + ',' + typeof Uint8Array.of);
p('brand check dataview', (function() { try { Uint8Array.prototype.toBase64.call(new DataView(new ArrayBuffer(1))); return 'no throw'; } catch (e) { return e.constructor.name; } })());

/* encoders */
p('enc empty', JSON.stringify(new Uint8Array(0).toBase64()) + ' ' + JSON.stringify(new Uint8Array(0).toHex()));
p('enc 1-byte', new Uint8Array([251]).toBase64() + ' ' + new Uint8Array([251]).toHex());
p('enc 2-byte', new Uint8Array([251, 255]).toBase64() + ' ' + new Uint8Array([251, 255]).toHex());
p('enc 3-byte', new Uint8Array([251, 255, 254]).toBase64() + ' ' + new Uint8Array([251, 255, 254]).toHex());
p('enc url', new Uint8Array([251, 255, 254]).toBase64({ alphabet: 'base64url' }));
p('enc url omit', new Uint8Array([251, 255, 254]).toBase64({ alphabet: 'base64url', omitPadding: true }));
p('enc omit 1', new Uint8Array([251]).toBase64({ omitPadding: true }));
p('enc omit 2', new Uint8Array([251, 255]).toBase64({ omitPadding: true }));
p('enc omit 3', new Uint8Array([251, 255, 254]).toBase64({ omitPadding: true }));
p('enc omitPadding falsy-truthy', [null, 0, 1, '', 'yes', false, true].map(function(o) { return new Uint8Array([251]).toBase64({ omitPadding: o }); }).join(','));
p('enc extra keys ignored', new Uint8Array([1]).toBase64({ alphabet: 'base64', junk: [], nope: 1 }));
p('enc null options', (function() { try { new Uint8Array([1]).toBase64(null); } catch (e) { return e.constructor.name + ': ' + e.message; } })());
p('enc bad alphabet string', (function() { try { new Uint8Array([1]).toBase64({ alphabet: 'base64x' }); } catch (e) { return e.message; } })());

/* decoders — happy paths */
p('dec hello', JSON.stringify(Uint8Array.fromBase64('SGVsbG8gd29ybGQ=')));
p('dec url alphabet', JSON.stringify(Uint8Array.fromBase64('-_-_', { alphabet: 'base64url' })));
p('dec whitespace everywhere', JSON.stringify(Uint8Array.fromBase64(' SGVs\nbG8g\r\nd2\t9y\rbGQ= ')));
p('dec ws between units', JSON.stringify(Uint8Array.fromBase64('T Q ==')));
p('dec empty', JSON.stringify(Uint8Array.fromBase64('')));
p('dec ws only', JSON.stringify(Uint8Array.fromBase64(' \n\r\t\f')));
p('dec loose tail 2-char', JSON.stringify(Uint8Array.fromBase64('TWF')));
p('dec loose tail 3-char', JSON.stringify(Uint8Array.fromBase64('SGVsbG8')));
p('dec hex mixed case', JSON.stringify(Uint8Array.fromHex('00fFA9bC')));
p('dec hex empty', JSON.stringify(Uint8Array.fromHex('')));

/* decoders — grammar law (node is the law; spec text deviates) */
var grammar = ['TQ=', 'TQ===', 'TWE==', 'A===', 'TQ==TQ==', 'TWF==', 'A=A', 'x=', 'x==', 'x===', 'A=', 'A==',
  'TQ', 'TWE', 'TWF', 'A', 'TQ=AAEC', '=TQ=', 'TQ==AAEC'];
for (var i = 0; i < grammar.length; i++) {
  t('grammar ' + JSON.stringify(grammar[i]), function(s) { return function() { return JSON.stringify(Uint8Array.fromBase64(s)); }; }(grammar[i]));
}
for (var strictCases of [['TQ', 'single'], ['TWE', 'single'], ['TWF', 'single'], ['AR==', 'bits'], ['TQ=', 'single'], ['TWFu', 'ok'], ['TWE=', 'ok'], ['TQ==', 'ok']]) {
  t('strict ' + JSON.stringify(strictCases[0]), function(s) { return function() {
    return JSON.stringify(Uint8Array.fromBase64(s, { lastChunkHandling: 'strict' }));
  }; }(strictCases[0]));
}
for (var sbpCases of ['TWF', 'TQ', 'A', 'TQ=', 'TQ==', 'TQ===', 'x', 'TWFu']) {
  t('sbp ' + JSON.stringify(sbpCases), function(s) { return function() {
    return JSON.stringify(Uint8Array.fromBase64(s, { lastChunkHandling: 'stop-before-partial' }));
  }; }(sbpCases));
}

/* options law */
t('alphabet url rejects plus', function() { return JSON.stringify(Uint8Array.fromBase64('+/+/', { alphabet: 'base64url' })); });
t('alphabet std rejects dash', function() { return JSON.stringify(Uint8Array.fromBase64('-_-_')); });
p('alphabet bad strings', ['BASE64', '', 'base64x', 'url'].map(function(a) {
  try { Uint8Array.fromBase64('TQ', { alphabet: a }); return 'no-throw'; } catch (e) { return e.message; }
}).join(' | '));
p('lench bad strings', ['loose', 'Strict', 'stop', 'stop-before', 'loose1'].map(function(a) {
  try { Uint8Array.fromBase64('TQ', { lastChunkHandling: a }); return 'ok'; } catch (e) { return e.message; }
}).join(' | '));
p('lench case-insensitive?', ['LOOSE', 'Loose'].map(function(a) {
  try { return JSON.stringify(Uint8Array.fromBase64('TQ', { lastChunkHandling: a })); } catch (e) { return 'threw'; }
}).join(' | '));
p('alphabet 0/false/null', [0, false, null].map(function(a) {
  try { Uint8Array.fromBase64('TQ', { alphabet: a }); return 'no-throw'; } catch (e) { return e.message; }
}).join(' | '));
p('lench null', (function() { try { Uint8Array.fromBase64('TQ', { lastChunkHandling: null }); return 'no-throw'; } catch (e) { return e.message; } })());
p('omitPadding ignored decode-side', JSON.stringify(Uint8Array.fromBase64('TQ', { omitPadding: true })));

/* input-type law */
p('fromBase64 non-string', [42, null, {}, [], undefined].map(function(i) {
  try { Uint8Array.fromBase64(i); return 'no-throw'; } catch (e) { return e.constructor.name + ': ' + e.message; }
}).join(' | '));
p('fromHex non-string', [42, null, {}, []].map(function(i) {
  try { Uint8Array.fromHex(i); return 'no-throw'; } catch (e) { return e.constructor.name + ': ' + e.message; }
}).join(' | '));

/* hex law */
for (var hexBad of ['0', 'abc', 'zz', '0g', '00ffgg', 'abi', 'gg']) {
  t('hex ' + JSON.stringify(hexBad), function(s) { return function() { return JSON.stringify(Uint8Array.fromHex(s)); }; }(hexBad));
}
p('hex uppercase accepted', JSON.stringify(Uint8Array.fromHex('FF00aA')));

/* setFromBase64 / setFromHex — streaming writes, {read, written} */
function setB(l, input, size, opts) {
  var d = new Uint8Array(size);
  try { p(l, JSON.stringify(d.setFromBase64(input, opts)) + ' d=' + d.join(',')); }
  catch (e) { p(l, 'threw ' + e.message + ' | d=' + d.join(',')); }
}
function setH(l, input, size) {
  var d = new Uint8Array(size);
  try { p(l, JSON.stringify(d.setFromHex(input)) + ' d=' + d.join(',')); }
  catch (e) { p(l, 'threw ' + e.message + ' | d=' + d.join(',')); }
}
setB('set basic', 'SGVsbG8gd29ybGQ=', 32);
setB('set dst small — all-or-nothing chunk', 'AAECBQ==', 2);
setB('set dst exact', 'AAECAwQ=', 3);
setB('set dst full stops mid-stream', 'AAECBQge', 3);
setB('set dst(0) returns without scanning', 'AAEC!!', 0);
setB('set maxLength 0 ignores junk', '!!!', 0);
setB('set final tail drops when full', 'AAECBQ', 3);
setB('set final tail writes when room', 'AB', 1);
setB('set final tail dropped when full', 'AAA', 1);
setB('set padded tail writes', 'TQ==', 1);
setB('set padded tail dropped when full', 'AAABTQ==', 1);
setB('set padded tail full group boundary', 'AAAAABBB', 4);
setB('set mid-stream error keeps writes', 'AAECBQ!!', 8);
setB('set stop-before-partial drops tail', 'SGVsbG8', 32, { lastChunkHandling: 'stop-before-partial' });
setB('set stop-before-partial padded stop', 'TQ==', 32, { lastChunkHandling: 'stop-before-partial' });
setB('set bad char after two groups', 'QUJDREVG!!', 32);
setH('set hex basic', '0001ff10', 8);
setH('set hex odd length writes nothing', 'abi', 8);
setH('set hex mid-stream error keeps bytes', '00ffgg', 6);
setH('set hex dst full stops', '00ff00aa', 2);
setH('set hex even-length check first', '0g0', 8);
setH('set hex dst(0)', '00ff', 0);
setH('set hex dst(0) odd still throws', '0', 0);

/* roundtrips across all 256 byte values */
var bytes = new Uint8Array(256);
for (var i = 0; i < 256; i++) bytes[i] = i;
for (var cut = 1; cut <= 5; cut++) {
  var part = bytes.subarray(0, cut);
  p('roundtrip ' + cut, JSON.stringify(Uint8Array.fromBase64(part.toBase64())) === JSON.stringify(part));
}
p('roundtrip 255', JSON.stringify(Uint8Array.fromBase64(bytes.subarray(0, 255).toBase64())).length);
p('roundtrip url 253', JSON.stringify(Uint8Array.fromBase64(bytes.subarray(0, 253).toBase64({ alphabet: 'base64url' }), { alphabet: 'base64url' })).length);
p('roundtrip omitPadding', JSON.stringify(Uint8Array.fromBase64(bytes.subarray(0, 253).toBase64({ omitPadding: true }))).length);
p('roundtrip hex 256', JSON.stringify(Uint8Array.fromHex(bytes.toHex())).length);

/* {read, written} object face */
var rw = new Uint8Array(4).setFromBase64('AAECAw==');
p('rw face keys', Object.keys(rw).join(','));
p('rw face values', rw.read + ',' + rw.written);
p('rw proto is Object.prototype', Object.getPrototypeOf(rw) === Object.prototype);
var rwx = new Uint8Array(2).setFromHex('00ff');
p('rw hex values', rwx.read + ',' + rwx.written);

console.log(log.join('\n'));
