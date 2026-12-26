// The mikroauth demand driver — census twin. Runs the real
// bundle (vendored at
// test/vendor/mikroauth.mjs; mikroconf/mikroserve/pikodb aliased to
// the standing vendor bundles, mikromail inlined — tls/net ride their
// out-of-profile namespaces and the driver never calls a live send path).
//
// The PikoDB-backed providers stay untouched: the in-memory provider
// pair is the deterministic twin lane — in-process storage plus a
// captured outbox. Every per-run value (ids, iat/exp, refresh tokens)
// prints only as shape/length/boolean; every message and error row
// prints verbatim.
const SECRET = "0123456789abcdef0123456789abcdef";
const t = (f) => { try { const r = f(); return r instanceof Promise ? "PROMISE" : r; } catch (e) { return "THROW:" + e.message; } };

// — JsonWebToken: the HS256 laws (createHmac sha256 + base64url faces)
const jwt = new JsonWebToken(SECRET);
const tok = jwt.sign({ sub: "alice", role: "admin" }, { issuer: "https://myapp.example", exp: 3600 });
console.log("jwt-shape:", tok.split(".").length, /^[A-Za-z0-9_-]+$/.test(tok.replace(/\./g, "")));
const ver = jwt.verify(tok);
console.log("jwt-verify:", ver.sub, ver.role, ver.iss, typeof ver.iat, typeof ver.exp);
console.log("jwt-roundtrip:", jwt.verify(jwt.sign({ sub: "x" }, {})).sub);
console.log("jwt-tamper:", t(() => jwt.verify(tok.slice(0, -2) + "xx")));
console.log("jwt-expired:", t(() => jwt.verify(jwt.sign({ sub: "x" }, { exp: -100 }))));
console.log("jwt-nbf:", t(() => jwt.verify(jwt.sign({ sub: "x" }, { notBefore: 3600 }))));
console.log("jwt-issuer:", t(() => jwt.verify(tok, { issuer: "https://other.example" })));

// — MikroAuth over the in-memory provider pair
const inbox = [];
const emailProvider = new InMemoryEmailProvider({ onSend: (m) => inbox.push(m) });
const auth = new MikroAuth({ auth: { jwtSecret: SECRET }, email: {} }, emailProvider, new InMemoryStorageProvider());

const tr = await auth.createToken({ email: "user@example.com", username: "ex", role: "user", ip: "1.2.3.4" });
console.log("create:", tr.tokenType, tr.exp, tr.accessToken.split(".").length, tr.refreshToken.length >= 16);
const pay = auth.verify(tr.accessToken);
console.log("verify:", pay.sub, pay.username, pay.role, pay.metadata.ip);

{
  const req = { headers: { authorization: "Bearer " + tr.accessToken } };
  const passed = [];
  auth.authenticate(req, (e) => passed.push(e ? "ERR:" + e.message : "ok"));
  console.log("mw-ok:", passed.join("|"), req.user ? req.user.email : "?");
}
{
  const req = { headers: {} };
  const got = [];
  auth.authenticate(req, (e) => got.push(e ? e.message : "ok"));
  console.log("mw-none:", got.join("|"));
}
{
  const req = { headers: { authorization: "Bearer not.a.jwt" } };
  const got = [];
  auth.authenticate(req, (e) => got.push(e ? e.message : "ok"));
  console.log("mw-bad:", got.join("|"));
}

console.log("create-bad:", await auth.createToken({ email: "nope" }).then(() => "no-throw", (e) => "ERR:" + e.message));

// — the magic-link lane: storage writes + the captured outbox
const ml = await auth.createMagicLink({ email: "magic@example.com" });
console.log("ml:", JSON.stringify(ml));
console.log("ml-outbox:", inbox[0].to, JSON.stringify(inbox[0].subject), JSON.stringify(inbox[0].from));
{
  const u = new URL(/https?:\/\/\S+/.exec(inbox[0].text)[0]);
  const magicToken = u.searchParams.get("token");
  console.log("ml-link:", u.origin + u.pathname, u.searchParams.get("email"), magicToken.length >= 16);
  const vt = await auth.verifyToken({ token: magicToken, email: "magic@example.com" });
  console.log("ml-verify:", vt.tokenType, vt.exp, vt.accessToken.split(".").length);
  console.log("ml-reuse:", await auth.verifyToken({ token: magicToken, email: "magic@example.com" }).then(() => "no-throw", (e) => "ERR:" + e.message));
  console.log("ml-mismatch-email:", await auth.verifyToken({ token: magicToken, email: "magic2@example.com" }).then(() => "no-throw", (e) => "ERR:" + e.message));
}

// — the refresh/rotation/session family over the in-memory store
const rf = await auth.refreshAccessToken(tr.refreshToken);
console.log("refresh:", rf.tokenType, rf.exp, rf.refreshToken !== tr.refreshToken ? "rotated" : "stale");
console.log("refresh-dead:", await auth.refreshAccessToken("dead" + "beefbeefbeef").then(() => "no-throw", (e) => "ERR:" + e.message));
const ctx = (rt) => ({ user: { email: "user@example.com" }, body: { refreshToken: rt } });
const s1 = await auth.getSessions(ctx(rf.refreshToken));
console.log("sessions-1:", s1.sessions.length, s1.sessions[0].id.slice(-3), s1.sessions[0].isCurrentSession === true ? "current-starred" : "?");
console.log("logout:", JSON.stringify(await auth.logout(rf.refreshToken)));
const s2 = await auth.getSessions(ctx(tr.refreshToken));
console.log("sessions-2:", s2.sessions.length);
console.log("revoke:", JSON.stringify(await auth.revokeSessions(ctx(tr.refreshToken))));
const s3 = await auth.getSessions(ctx(tr.refreshToken));
console.log("sessions-3:", s3.sessions.length);

process.exit(0);
