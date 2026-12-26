// mikro-only server for the fetch-queue overflow gate — serves 200 on
// every path on 29496. No delays anywhere: the 16/64/20 split is
// decided synchronously at issue time, before any I/O can complete.
import http from "node:http";
const app = http.createServer((req, res) => {
  res.setHeader("Content-Type", "text/plain");
  res.setHeader("Content-Length", "2");
  res.end("ok");
});
app.listen(29496, "127.0.0.1", () => console.log("server ready"));
