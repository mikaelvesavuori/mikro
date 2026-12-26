// Function statics and the construction/instanceof anchor :
// assigning any own property to a plain function (a "FnProp" record)
// must not hide its prototype — construction mints instances chained
// to it, instanceof finds it, and an explicit F.prototype write goes
// to the plain registry. Class/native records keep ownership.
// Pinned byte-true vs the Node 26 oracle.
function F(message) {
  if (!(this instanceof F)) return new F(message);
  this.message = message;
}
F.staticFlag = 1;
const e1 = new F('a');
console.log('ownprops default proto:', e1 instanceof F, e1.message);
F.prototype = { tag: 'explicit' };
const e2 = new F('b');
console.log('explicit write after static:', e2 instanceof F, e2.tag);
console.log('read F.prototype.tag:', F.prototype.tag);
console.log('e2 instanceof Object:', e2 instanceof Object);
function G() {}
G.prototype = { tag: 'g' };
G.staticAfter = 2;
const g = new G();
console.log('proto-then-static read:', G.prototype.tag, g instanceof G, g.tag);
class C { static s = 1; m() { return 'c'; } }
const c = new C();
console.log('class static + instanceof:', c instanceof C);
const E = new Error('x');
console.log('error instanceof:', E instanceof Error);
