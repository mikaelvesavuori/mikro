// The mikromail-gate smarthost fixture — a plaintext SMTP endpoint
// hand-rolled in node (no packages). Deliberately does not advertise
// STARTTLS or AUTH: mikromail (config: secure:false,
// skipAuthentication) must stay on the plaintext path, which is the
// tier mikro ships (TLS terminates at the edge, /0004).
// Logs one line per step; nondeterministic headers (Date, Message-id)
// are filtered so transcripts diff byte-identically across engines.
import net from "node:net";

const srv = net.createServer((socket) => {
  let buf = Buffer.alloc(0);
  let inData = false;
  const send = (line) => socket.write(line + "\r\n");
  socket.write("220 fixture ESMTP\r\n");
  socket.on("data", (d) => {
    buf = Buffer.concat([buf, d]);
    for (;;) {
      const idx = buf.indexOf("\r\n");
      if (idx < 0) break;
      const line = buf.subarray(0, idx).toString("utf8");
      buf = buf.subarray(idx + 2);
      if (inData) {
        if (line === ".") {
          inData = false;
          console.log("data:end");
          send("250 2.0.0 Ok: queued as FIXTURE123");
        } else if (/^(Message-ID|Date):/i.test(line)) {
          /* nondeterministic — filtered from the twin diff */
        } else {
          console.log("line: \"" + line + "\"");
        }
        continue;
      }
      const upper = line.toUpperCase();
      if (upper.startsWith("EHLO")) {
        console.log("ehlo");
        socket.write("250-fixture\r\n250 HELP\r\n");
      } else if (upper.startsWith("MAIL FROM:")) {
        console.log("mail from: " + line.slice("MAIL FROM:".length));
        send("250 2.1.0 Ok");
      } else if (upper.startsWith("RCPT TO:")) {
        console.log("rcpt to: " + line.slice("RCPT TO:".length));
        send("250 2.1.5 Ok");
      } else if (upper === "DATA") {
        console.log("data");
        send("354 End data with <CR><LF>.<CR><LF>");
        inData = true;
      } else if (upper === "RSET") {
        console.log("rset");
        send("250 2.0.0 Ok");
      } else if (upper === "QUIT") {
        console.log("quit");
        send("221 2.0.0 Bye");
        socket.end();
      } else {
        send("502 5.5.2 Error: command not recognized");
      }
    }
  });
});
srv.listen(3048, "127.0.0.1", () => console.log("smtp sink ready"));
