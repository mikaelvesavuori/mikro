// The mikromail demand driver — census twin for the last
// uncensused package. Exercises the smarthost face over mikro's
// plaintext node:net sockets (; TLS stays at the edge,
// /0004) against the fixture SMTP server the gate recipe
// starts. The MikroMail wrapper's MX check does DNS — skipped via
// skipMXRecordCheck (a network-free gate); the wrapper's own "Message
// id:" print carries a random id — bypassed by driving the inner
// smtpClient directly (the wrapper's remaining logic is argument
// plumbing, pinned by this config's happy path).
const mailer = new MikroMail({
  configFilePath: "test/mikromail-gate/no-such-config.json",
  config: {
    host: "127.0.0.1",
    port: 3048,
    secure: false,
    user: "edge@example.com",
    password: "unused",
    skipAuthentication: true,
    skipMXRecordCheck: true,
    clientName: "mikro-gate",
    timeout: 5000,
    maxRetries: 0
  }
});
const r = await mailer.smtpClient.sendEmail({
  from: "edge@example.com",
  to: "dest@example.net",
  subject: "gate hello",
  text: "line one\nline two"
});
console.log("send success:", r.success);
if (!r.success) console.log("error:", r.error);
console.log("messageId ok:", typeof r.messageId === "string" && r.messageId.length > 0);
await mailer.smtpClient.close();
console.log("done");
