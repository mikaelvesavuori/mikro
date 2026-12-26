/* — the delete-reference law, byte-probed against Node 26.
 *
 * Delete's operand binds one UnaryExpression. Parens are
 * reference-transparent only through nested parens (V8 law);
 * &&/||/??/?:/,/arithmetic are all non-references, so `delete` of them
 * yields true without deleting anything. A spilled member reference
 * consumed by `delete` deletes the property; a bare (parenthesized)
 * identifier is the early SyntaxError in strict mode. Compound-member
 * calls/tags are values — `delete o.m()` is delete-of-a-call-result
 * (true, the method survives). Method reads followed by '.', '[', '=',
 * compound-ops, '++/--', calls, tags keep their position: the delete
 * arm never consumes them. Generated against the Node 26 oracle.
 */

'use strict';

const t = (label, f) => {
  try { console.log(label, '->', String(f())); }
  catch (e) { console.log(label, '->', e.name + ' | ' + e.message); }
};

const o = { f: 3, g: 4 };
t('delete o.f            ', () => delete o.f);
const a = { f: 3, g: 4 };
t('delete (a.f)          ', () => { const r = delete (a.f); return r + ' a.f=' + a.f; });
const b = { f: 3 };
t('delete ((b.f))        ', () => { const r = delete ((b.f)); return r + ' b.f=' + b.f; });
const c = { f: 3 };
t('delete (((c.f)))      ', () => { const r = delete (((c.f))); return r + ' c.f=' + c.f; });
const d = { f: 3 };
t('delete (d.f * 1)      ', () => { const r = delete (d.f * 1); return r + ' d.f=' + d.f; });
const e = { f: 3 };
t('delete ((e.f) * 1)    ', () => { const r = delete ((e.f) * 1); return r + ' e.f=' + e.f; });
const g2 = { f: 3 };
t('delete (g2.f + 0)     ', () => { const r = delete (g2.f + 0); return r + ' g2.f=' + g2.f; });
const h = { f: 3, g: 4 };
t('delete (h.f, h.g)     ', () => { const r = delete (h.f, h.g); return r + ' f=' + h.f + ' g=' + h.g; });
const i = { f: 3 };
t('delete (i.f ?? 7)     ', () => { const r = delete (i.f ?? 7); return r + ' i.f=' + i.f; });
const j = { f: 0 };
t('delete (0 && j.f)     ', () => { const r = delete (0 && j.f); return r + ' j.f=' + j.f; });
const k = { f: 3 };
t('delete (typeof k.f)   ', () => { const r = delete (typeof k.f); return r + ' k.f=' + k.f; });
const m = { f: 3 };
t('delete (m.f).f         ', () => delete (m.f).f);
const n = { f: { h: 9 } };
t('delete (n.f).h         ', () => { const r = delete (n.f).h; return r + ' n.f.h=' + n.f.h; });
const p = { f: { h: 9 } };
t('delete ((p.f).h)      ', () => { const r = delete ((p.f).h); return r + ' p.f.h=' + p.f.h; });
const q = { f: { h: 9 } };
t('delete (q.f)[\'h\']    ', () => { const r = delete (q.f)['h']; return r + ' q.f.h=' + q.f.h; });
const s = { f: 3 };
t('delete [s.f]           ', () => { const arr = [s.f]; const r = delete (arr[0]); return r + ' arr0=' + arr[0]; });
const w = { f: 3 };
t('delete (w, 5)          ', () => { const r = delete (w, 5); return r + ' w.f=' + w.f; });
const x = { f: 3 };
t('delete (true ? x.f : 1)', () => { const r = delete (true ? x.f : 1); return r + ' x.f=' + x.f; });
const y = { f: 3 };
t('delete (y.f || 9)      ', () => { const r = delete (y.f || 9); return r + ' y.f=' + y.f; });
const z = { f: 3 };
t('delete (0 || z.f)      ', () => { const r = delete (0 || z.f); return r + ' z.f=' + z.f; });
const u = { f: 3 };
t('delete (u.f * 1) mul   ', () => { const r = delete (u.f * 1); return r + ' u.f=' + u.f; });
const w2 = { m() { return 100; } };
t('delete w2.m()          ', () => { const r = delete w2.m(); return r + ' w2.m=' + typeof w2.m; });
const w3 = { f: 3 };
t('delete (w3.f) + 1      ', () => { const r = delete (w3.f) + 1; return r + ' w3.f=' + w3.f; });
t('delete new Object()    ', () => delete (new Object()));
t('delete (\\`\\${1}\\`)   ', () => delete (`${1}`));
