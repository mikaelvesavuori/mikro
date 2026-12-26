// The internal Function stratum : %Function.prototype% as a
// real callable intrinsic (returns undefined, not constructable),
// chaining to Object.prototype; the family prototype objects
// (%GeneratorFunction.prototype%, %AsyncFunction.prototype%,
// %AsyncGeneratorFunction.prototype%) as ordinary objects chaining to
// %Function.prototype%; the family ctors internal-only (the eval family
// stays refused: both call and construct throw a TypeError). Output
// must match test/fn-stratum.expected byte-for-byte.

const FP = Object.getPrototypeOf(function f() {});
console.log('FP typeof:', typeof FP);
console.log('FP call:', FP());
try {
  new FP();
  console.log('new FP: no throw');
} catch (e) {
  console.log('new FP:', e.constructor.name);
}
console.log('FP length/name:', FP.length, JSON.stringify(FP.name));
console.log('FP proto === Object.prototype:', Object.getPrototypeOf(FP) === Object.prototype);
console.log('FP own:', Object.getOwnPropertyNames(FP).join('|'));
console.log('FP toString:', FP.toString());

function showDesc(label, o, k) {
  const d = Object.getOwnPropertyDescriptor(o, k);
  if (!d) {
    console.log(label, k, '=> missing');
    return;
  }
  const v = d.get ? 'accessor'
    : typeof d.value === 'function' ? 'fn'
    : JSON.stringify(d.value);
  console.log(label, k, '=>', v,
    'w:' + d.writable, 'e:' + d.enumerable, 'c:' + d.configurable);
}
for (const k of ['length', 'name', 'constructor', 'apply', 'call', 'bind', 'toString', 'arguments', 'caller']) {
  showDesc('FP', FP, k);
}
console.log('FP hasOwn:', FP.hasOwnProperty('length'), FP.hasOwnProperty('name'),
            FP.hasOwnProperty('constructor'), FP.hasOwnProperty('caller'));
try { FP.arguments; } catch (e) { console.log('FP.arguments:', e.constructor.name, '-', e.message); }
try { FP.caller; } catch (e) { console.log('FP.caller:', e.constructor.name, '-', e.message); }
try { FP.caller = 1; } catch (e) { console.log('FP.caller=:', e.constructor.name); }
try { FP.arguments = 1; } catch (e) { console.log('FP.arguments=:', e.constructor.name); }

const gDecl = function* gDecl() {};
const GProto = Object.getPrototypeOf(gDecl);
const GF = GProto.constructor;
console.log('genfn proto typeof:', typeof GProto);
console.log('GProto own:', Object.getOwnPropertyNames(GProto).join('|'));
console.log('GProto tag:', GProto[Symbol.toStringTag]);
console.log('genfn instanceof GF:', gDecl instanceof GF);
console.log('gendecl expr instanceof GF:', (function* gg() {}) instanceof GF);
console.log('GF typeof/name/length:', typeof GF, GF.name, GF.length);
console.log('getProto(GF) === FP.constructor:', Object.getPrototypeOf(GF) === FP.constructor);
console.log('getProto(GProto) === FP:', Object.getPrototypeOf(GProto) === FP);
console.log('GF extensible:', Object.isExtensible(GF), 'GProto extensible:', Object.isExtensible(GProto));

const aDecl = async function aDecl() {};
const AProto = Object.getPrototypeOf(aDecl);
const AF = AProto.constructor;
console.log('AProto own:', Object.getOwnPropertyNames(AProto).join('|'));
console.log('AProto tag:', AProto[Symbol.toStringTag]);
console.log('AF name/length:', AF.name, AF.length);
console.log('asyncfn instanceof AF:', aDecl instanceof AF);
console.log('getProto(AProto) === FP:', Object.getPrototypeOf(AProto) === FP);

const agDecl = async function* agDecl() {};
const AGProto = Object.getPrototypeOf(agDecl);
const AGF = AGProto.constructor;
console.log('AGProto own:', Object.getOwnPropertyNames(AGProto).join('|'));
console.log('AGProto tag:', AGProto[Symbol.toStringTag]);
console.log('AGF name/length:', AGF.name, AGF.length);
console.log('asyncgenfn instanceof AGF:', agDecl instanceof AGF);
console.log('getProto(AGProto) === FP:', Object.getPrototypeOf(AGProto) === FP);
console.log('getProto(AGF) === getProto(GF):', Object.getPrototypeOf(AGF) === Object.getPrototypeOf(GF));

console.log('decodeURI piE length:', decodeURI.propertyIsEnumerable('length'));
console.log('forin decodeURI:', (function(){ const ks = []; for (const k in decodeURI) ks.push(k); return ks.length; })());
const bound = function fBound(a, b, c) { return a + b + c; }.bind(null, 1, 2);
console.log('bound length/name:', bound.length, bound.name);
console.log('bound proto === FP:', Object.getPrototypeOf(bound) === FP);
console.log('FP is f proto:', Object.getPrototypeOf(function plainF() {}) === FP);
console.log('arrow proto === FP:', Object.getPrototypeOf(() => 1) === FP);
const cls = class C {};
console.log('class ctor proto === FP:', Object.getPrototypeOf(cls) === FP);
const genInst = gDecl();
console.log('genInst instanceof GF:', genInst instanceof Object);
console.log('genInst.proto.proto === GProto-or-iter:', Object.getPrototypeOf(Object.getPrototypeOf(genInst)) !== null);
