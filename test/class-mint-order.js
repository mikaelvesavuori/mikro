/* pin — class own-property mint order, attribute faces, and
 * the JS-closure virtual owns. Byte-parity with node (make test).
 *
 * instance prototype: integer-like asc, constructor, strings (insertion)
 * static: integer-like asc, length, name, prototype,
 * methods/accessors in source order, then static
 * blocks + fields in source order (evaluation
 * interleaves blocks and fields by position)
 * attributes: methods/accessors non-enumerable (mint), static
 * fields enumerable; the prototype's constructor is
 * configurable; the class .prototype is W:false,
 * E:false, C:false; JS closures' virtual owns are
 * length/name {w:false,e:false,c:true} and, for
 * constructors, prototype {w:true,e:false,c:false}
 */
const lines = [];

class C { a() {} [1]() {} c() {} [2]() {} }
lines.push('C.proto: ' + Object.getOwnPropertyNames(C.prototype).join(','));
lines.push('C.proto keys: ' + JSON.stringify(Object.keys(C.prototype)));
lines.push('C.gOPN: ' + Object.getOwnPropertyNames(C).join(','));
lines.push('C.keys: ' + JSON.stringify(Object.keys(C)));

class D { static f = 'F'; static m() {} static g = 'G'; static n() {} }
lines.push('D.gOPN: ' + Object.getOwnPropertyNames(D).join(','));
lines.push('D.keys: ' + JSON.stringify(Object.keys(D)));

const log = [];
class E {
  static a() { log.push('a'); }
  static x = (log.push('x'), 1);
  static { log.push('b1'); }
  static y = (log.push('y'), 2);
  static { log.push('b2'); }
}
lines.push('E eval: ' + log.join('|'));
lines.push('E.gOPN: ' + Object.getOwnPropertyNames(E).join(','));

class F { constructor() {} get x() { return 1; } set x(v) {} }
lines.push('F.proto: ' + Object.getOwnPropertyNames(F.prototype).join(','));
const fd = Object.getOwnPropertyDescriptor(F.prototype, 'x');
lines.push('F.x accessor enum/config: ' + fd.enumerable + '/' + fd.configurable);
const ctorD = Object.getOwnPropertyDescriptor(F.prototype, 'constructor');
lines.push('F.ctor enum/config: ' + ctorD.enumerable + '/' + ctorD.configurable);
const protD = Object.getOwnPropertyDescriptor(F, 'prototype');
lines.push('F.prototype w/e/c: ' + protD.writable + '/' + protD.enumerable + '/' + protD.configurable);

const PJ = function(a, b) { return a + b; };
lines.push('PJ.gOPN: ' + Object.getOwnPropertyNames(PJ).join(','));
lines.push('PJ.length desc: ' + JSON.stringify(Object.getOwnPropertyDescriptor(PJ, 'length')));
lines.push('PJ.proto w/e/c: ' + Object.getOwnPropertyDescriptor(PJ, 'prototype').writable + '/' +
            Object.getOwnPropertyDescriptor(PJ, 'prototype').enumerable + '/' +
            Object.getOwnPropertyDescriptor(PJ, 'prototype').configurable);
const arrow = () => {};
lines.push('arrow.gOPN: ' + Object.getOwnPropertyNames(arrow).join(','));
lines.push('arrow proto desc: ' + String(Object.getOwnPropertyDescriptor(arrow, 'prototype')));
const genM = { *gm() {} }.gm;
lines.push('genMethod.gOPN: ' + Object.getOwnPropertyNames(genM).join(','));
const genF = function* gF() {};
lines.push('genF.gOPN: ' + Object.getOwnPropertyNames(genF).join(','));
lines.push('genF.proto w/e/c: ' + Object.getOwnPropertyDescriptor(genF, 'prototype').writable + '/' +
            Object.getOwnPropertyDescriptor(genF, 'prototype').enumerable + '/' +
            Object.getOwnPropertyDescriptor(genF, 'prototype').configurable);
const bound = PJ.bind(null, 1);
lines.push('bound.gOPN: ' + Object.getOwnPropertyNames(bound).join(','));
lines.push('bound.length desc: ' + JSON.stringify(Object.getOwnPropertyDescriptor(bound, 'length')));
lines.push('bound.keys: ' + JSON.stringify(Object.keys(bound)));

console.log(lines.join('\n'));
