/* — the event-loop priority lanes, pinned in node's
 * order. nextTick outranks promise reactions
 * at every drain point, drains fully (FIFO, re-entrant additions
 * included), and forwards its callback arguments like the timer
 * family; queueMicrotask rides with the promises. Ticks enqueued
 * during a promise drain wait for the lane to empty — the second
 * pass of the checkpoint. The refusal family is node's
 * validateFunction texts (ERR_INVALID_ARG_TYPE, both natives). */

// — the lane law at script end
console.log("start");
process.nextTick(() => console.log("nextTick-1"));
Promise.resolve().then(() => console.log("promise-1"));
console.log("sync-end");

// — arg forwarding (timer-family law); the slice bounds at 8
process.nextTick((q, w, ...rest) => console.log("tick-args:", q, w, rest.length), 9, "z", 1, 2, 3, 4, 5, 6, 7, 8, 9, 10);

// — re-entrant ticks drain before any promise reaction
process.nextTick(() => {
  console.log("tick-A");
  process.nextTick(() => console.log("tick-A-child"));
});
Promise.resolve().then(() => {
  console.log("promise-B");
  process.nextTick(() => console.log("tick-after-promise-B"));
});

// — queueMicrotask is FIFO with the promise lane (same lane, later position)
queueMicrotask(() => console.log("queueMicrotask"));
Promise.resolve().then(() => console.log("promise-C"));

// — ticks added during a promise drain wait for the lane to empty
Promise.resolve()
  .then(() => {
    console.log("p1");
    process.nextTick(() => console.log("tick-p1"));
  })
  .then(() => console.log("p2"));
process.nextTick(() => console.log("tick-first"));

// — the same law inside a timer callback (rows on the 10ms bands)
setTimeout(() => {
  console.log("timeout-1");
  process.nextTick(() => console.log("tick-in-timer"));
  Promise.resolve().then(() => console.log("promise-in-timer"));
}, 10);
setTimeout(() => console.log("timeout-2"), 20);

// — the refusal family (both natives, node's exact texts)
for (const v of [5, null, "s", true, [], {}, undefined]) {
  try {
    process.nextTick(v);
    console.log("no-throw:" + JSON.stringify(v));
  } catch (e) {
    console.log(JSON.stringify(e.message.split("\n")[0]));
  }
}
try {
  queueMicrotask(5);
  console.log("qm-no-throw");
} catch (e) {
  console.log(JSON.stringify(e.message.split("\n")[0]));
}
console.log("faces:", typeof process.nextTick, typeof queueMicrotask);

setTimeout(() => console.log("end"), 30);
