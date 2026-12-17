// The net-gate sink — / : a plain TCP echo server (the
// node oracle side of the live-io substrate). Reverses BYE with a fin.
import net from "node:net";

const srv = net.createServer((s) => {
  s.on("data", (d) => {
    const t = d.toString("utf8");
    if (t === "SPLIT\n") {
      /* the raw two-echo: nothing injected between the halves — every
       * wire segmentation of these two writes decodes to one é (the
       * streaming-decoder hold-back law both engines must obey) */
      s.write(Buffer.from([0xc3]));
      s.write(Buffer.from([0xa9, 0x0a]));
      return;
    }
    if (t === "BYE\n") { s.end("server-end\n"); return; }
    s.write("ack:" + t);
  });
});
srv.listen(3007, "127.0.0.1", () => console.log("sink ready"));
