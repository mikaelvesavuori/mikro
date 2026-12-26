// The live-gate server — / : the same ServerResponse
// code under node and mikro. /live is the G2 shape: write-then-return
// with late timer-driven writes and a late end; /buf pins that the
// buffered tier (end-in-handler) is byte-identical and untouched.
// Timer spacing rides the house bands (>= 30ms).
import http from "node:http";

const srv = http.createServer((req, res) => {
  if (req.url === "/live") {
    res.writeHead(200, { "content-type": "text/plain", "x-mark": "live" });
    res.write("tick1\n");
    setTimeout(() => res.write("tick2\n"), 30);
    setTimeout(() => res.write("tick3\n"), 60);
    setTimeout(() => res.end("done\n"), 90);
  } else if (req.url === "/live-headers") {
    // late writes with user headers set (the head lands at go-live)
    res.writeHead(201, { "content-type": "text/plain" });
    res.write("h1\n");
    setTimeout(() => res.write("h2\n"), 30);
    setTimeout(() => res.end(), 60);
  } else {
    res.writeHead(200, { "content-type": "text/plain" });
    res.end("buffered\n");
  }
});
srv.listen(3008, "127.0.0.1", () => console.log("live server ready"));
