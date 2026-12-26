// The SSE-gate client — run under both engines against the same sink.
// the reconnect row is this gate's reason to exist: the first stream
// ends; the client must re-dial with Last-Event-id: 42 (the id from
// the first stream) and the sink answers "resumed-42" — a transcript
// only possible if the header round-tripped. The close() row matters
// too: it stops the reconnect cycle (process exits).
// Note: node's EventSource is undici's experimental flag-gated
// implementation — `node --experimental-eventsource` is the oracle.
const t = (k, v) => console.log(k + ": " + v);

const s = new EventSource("http://127.0.0.1:3024/");
let msgs = 0;
s.onopen = () => t("open", "rs=" + s.readyState);
s.onmessage = (e) => {
  msgs++;
  t("msg", "data=" + e.data + " id=" + e.lastEventId);
  if (msgs >= 2) { s.close(); process.exit(0); }
};
s.onerror = () => t("error", "rs=" + s.readyState);
/* the watchdog keeps node's loop alive past the stream end (undici's
 * reconnect timer doesn't hold the loop open on its own; without this
 * the node twin exits before the reconnect). Both
 * engines deterministically reach msgs>=2 long before it. */
setTimeout(() => { console.log("TIMEOUT"); process.exit(1); }, 2000);
