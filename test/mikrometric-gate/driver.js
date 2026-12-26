// The mikrometric demand driver — census twin. Runs the real
// esbuild bundle (vendored at test/vendor/mikrometric.mjs): the bundle
// carries aws-metadata-utils inline and esbuild's CJS-interop prelude,
// including its named-function-expression shape.
//
// Determinism: flush() echoes the whole EMF payload (Timestamp:
// Date.now()) through process.stdout.write. Every row here — driver
// prints and package echoes alike — rides one captured write, the
// timestamps normalized to 0, and the pile drains through the real
// writer at the end. No console.* anywhere — console routing differs
// between mikro and node on this path, so every byte rides the
// captured write.
const realWrite = process.stdout.write.bind(process.stdout);
const pile = [];
process.stdout.write = (s) => { pile.push(String(s)); return true; };
const say = (s) => process.stdout.write(s + "\n");
const norm = (s) => s.replace(/"Timestamp":[0-9]+/g, '"Timestamp":0')
  .replace(/"id":"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"/g, '"id":"U"')
  .replace(/"timestamp":"[^"]+"/g, '"timestamp":"TS"')
  .replace(/"timestampEpoch":"[0-9]+"/g, '"timestampEpoch":"E"');

try { MikroMetric.start({}); say("start-empty: no-throw"); }
catch (e) { say("start-empty: " + e.name); }
try { MikroMetric.start({ namespace: "NS" }); say("start-half: no-throw"); }
catch (e) { say("start-half: " + e.name); }

const m = MikroMetric.start({ namespace: "NS", serviceName: "SVC" });
say("ns-svc: " + m.getNamespace() + " " + m.getServiceName());

m.putMetric("latency", 12.5, "Milliseconds");
m.putMetric("count", 3);
m.putDimension("room", "eu-1");
m.setProperty("regionCode", "se");
const emf = m.flush();
say("emf-service: " + emf.service);
say("emf-ns: " + emf._aws.CloudWatchMetrics[0].Namespace);
say("emf-dims: " + JSON.stringify(emf._aws.CloudWatchMetrics[0].Dimensions));
say("emf-metrics: " + JSON.stringify(emf._aws.CloudWatchMetrics[0].Metrics));
say("emf-ts: " + (emf._aws.Timestamp > 1500000000000 ? "sane" : "bad"));
const keys = Object.keys(emf).sort();
say("emf-keys: " + keys.join("|"));
const emf2 = m.flush();
say("reset: " + JSON.stringify(emf2._aws.CloudWatchMetrics[0].Metrics));

m.putDimension("solo", "x");
try { m.putMetric("k"); say("put-novalue: no-throw"); }
catch (e) { say("put-novalue: " + e.name); }
const emf3 = m.flush();
say("dim-only: " + JSON.stringify(emf3._aws.CloudWatchMetrics[0].Metrics) + " " + JSON.stringify(emf3.room) + " " + JSON.stringify(emf3.solo));

m.setCorrelationId("cid-9");
const emf4 = m.flush();
say("corr: " + emf4.correlationId);
m.setProperty("second", "two");
m.putMetric("late", 1);
const emf5 = m.flush();
say("prop-2: " + emf5.second);
say("dim-echo: " + (emf5.room ?? "gone") + " " + (emf5["solo"] ?? "gone"));

process.stdout.write = realWrite;
for (const row of pile) realWrite(norm(row));
