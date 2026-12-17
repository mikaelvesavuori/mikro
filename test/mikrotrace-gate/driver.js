// The mikrotrace demand driver — census twin. Runs the real
// esbuild bundle (vendored at test/vendor/mikrotrace.mjs) with
// aws-metadata-utils inlined. Same census tier as mikrometric.
//
// Determinism: ids (traceId via randomBytes) and spans' timestamps
// never print — only names, shapes, key order and deterministic
// sampling at level 100 (Math.random()*100 <= 100 is always true).
// The error classes echo their message through process.stdout.write —
// one captured channel, drained verbatim at the end.
const realWrite = process.stdout.write.bind(process.stdout);
const pile = [];
const norm = (s) => String(s)
  .replace(/"(spanId|spanParentId|traceId)":"[0-9a-f]+"/g, '"$1":"ID"')
  .replace(/"timestamp":"[^"]+"/g, '"timestamp":"TS"')
  .replace(/"timestampEpoch":"[0-9]+"/g, '"timestampEpoch":"E"')
  .replace(/"durationMs":[0-9]+/g, '"durationMs":0');
process.stdout.write = (s) => { pile.push(String(s)); return true; };
const say = (s) => process.stdout.write(s + "\n");

const t = MikroTrace.start({ serviceName: "SVC" });
say("tracer: " + (typeof t.start === "function") + " " + (t.constructor ? "ctor" : "?"));

const s1 = t.start("span-1");
const c1 = s1.getConfiguration();
say("cfg-keys: " + Object.keys(c1).sort().join("|"));
say("span-1: " + c1.spanName + " id:" + (typeof c1.spanId === "string" ? "str" : "?") + " parent:" + (c1.spanParentId ?? "none"));

const s2 = t.start("span-2", "span-1");
const c2 = s2.getConfiguration();
say("parent: " + (c2.spanParentId === c1.spanId ? "linked" : "unlinked") + " " + (c2.spanParentName ?? "?"));

try { t.start("span-1"); say("dupe: no-throw"); } catch (e) { say("dupe: " + e.name); }
try { t.start(""); say("noname: no-throw"); } catch (e) { say("noname: " + e.name); }
try { t.start("kid", "ghost"); say("noparent: no-throw"); } catch (e) { say("noparent: " + e.name); }

s1.setAttribute("attr.k", "v1");
s1.setAttributes({ "attr.a": 1, "attr.b": false });
const c1b = s1.getConfiguration();
say("attrs: " + c1b.attributes["attr.k"] + " " + c1b.attributes["attr.a"] + " " + c1b.attributes["attr.b"]);

s2.end();
const c2e = s2.getConfiguration();
say("ended: " + c2e.isEnded + " dur:" + (typeof c2e.durationMs === "number" ? "num" : "?"));

MikroTrace.setCorrelationId("cid-7");
const s3 = t.start("span-3");
say("corr: " + s3.getConfiguration().correlationId);

t.setSamplingRate(0);
say("sample-zero: " + t.isTraceSampled());
t.setSamplingRate(100);
say("sample-full: " + t.isTraceSampled() + " ret:" + t.setSamplingRate(200));
const s4 = t.start("span-4");
say("span-4: " + s4.getConfiguration().spanName + " " + (s4 === s4.getConfiguration() ? "?" : "cfg-fresh"));

t.removeSpan("span-4");
say("remove: ok");
t.endAll();
say("endAll: ok");

t.setParentContext("pc-1");
const s5 = t.start("span-5");
const th = t.getTraceHeader(s5.getConfiguration());
say("traceparent-shape: " + (/^[0-9a-f-]+$/.test(th) === true ? "hex" : "?") + " len:" + th.length + " dash:" + (th.split("-").length - 1));

MikroTrace.enrich({ staticMd: "E" });
const s6 = t.start("span-6");
const s6md = s6.getConfiguration();
const mdRoll = Object.keys(s6md).sort();
say("cfg-keys-6: " + (mdRoll.join("|").length > 0 ? "stable" : "?") + " " + (s6md.staticMd === "E" ? "enriched" : (s6md.metadata && s6md.metadata.staticMd) === "E" ? "meta" : "?"));

process.stdout.write = realWrite;
for (const row of pile) realWrite(norm(row));
