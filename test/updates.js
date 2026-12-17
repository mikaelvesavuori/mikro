// — prefix updates: members, elements, nested chains, cover parens —
let o = { n: 5, deep: { m: 10 } };
console.log("prefix prop:", --o.n, o.n);
console.log("prefix prop inc:", ++o.n, o.n);
console.log("prefix nested:", --o.deep.m, o.deep.m);
let arr = [1, 2];
console.log("prefix elem:", --arr[0], arr[0], ++arr[1], arr[1]);
let ident = 1;
--(ident);
console.log("cover prefix:", ident);
let zed = 4;
(zed) = 9;
console.log("cover assign:", zed);
let zed2 = 4;
(zed2) += 2;
console.log("cover compound:", zed2);
var xz;
var rx = ((xz) = 1);
console.log("nested cover:", xz, rx);
let postObj = { p: 3 };
console.log("postfix still:", postObj.p++, postObj.p);
// — the full Error constructor family —
console.log("ctors:", typeof EvalError, typeof URIError,
    new EvalError("e").message,
    new URIError("u").message,
    new URIError("u").constructor === URIError,
    Object.getPrototypeOf(new EvalError("e")).constructor === EvalError);
try { throw new EvalError("a"); } catch (e) { console.log("catch ctor:", e.constructor === EvalError, e.name); }
try { throw new URIError("b"); } catch (e) { console.log("catch uri:", e.constructor === URIError, e.name); }
// — class field initializers: nested arrows inherit the arguments ban,
// methods keep their own —
class Keeper { m() { return typeof arguments; } f = 5; }
console.log("method args ok:", new Keeper().m());
class WithArrow { f = (() => 1)(); }
console.log("arrow in field ok:", new WithArrow().f);
