// The mikrotext demand driver — census twin. The real
// entrypoint bundle (vendored at test/vendor/mikrotext.mjs) is a
// whole-package server: importing it boots startServer() — mikroserve
// over plain HTTP, the supported tier (https/http2 options stay the
// standing refusal; the default transport is http). The
// gate therefore boots the bundle as its own process under each
// engine and this client drives the full room lifecycle over local
// fetch — exactly the fetch-gate pattern, extended to a node-vs-mikro
// twin.
//
// Determinism: every per-run value (ids, session tokens, digests,
// ISO timestamps) is normalized key-wise in the transcript; the
// caller-supplied secrets (invite token, nonce, ciphertext,
// signature, the P-256 JWK) are fixed strings, so every validation
// path, error code and dedupe row is deterministic. Each response
// body is read exactly once (node refusal: "Body is unusable: Body
// has already been read") — parse, print and pass the parsed value.
const BASE = "http://127.0.0.1:29513";
const KEY = {
  kty: "EC", crv: "P-256",
  x: "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
  y: "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
};
const INVITE_TOKEN = "invite-token-1234567890ab";
const NONCE = "nonce-1234567890abcdef";
const CIPHER = "ciphertext-1_abcdefghijklmnopqrstuvwxyz012345";
const SIG = "sig-abcdefghijklmnopqrst";
// a valid relayed message: keyVersion 3 (the CURRENT_KEY_VERSION law),
// integer messageIndex, and the base64url chain fields
function message(over) {
  return Object.assign({
    keyVersion: 3,
    chainId: "chain-1234567890abcdef",
    messageIndex: 0,
    chainKeyNonce: "chainnonce-1234567890abcdef",
    chainKeyCiphertext: "chainkey-1_abcdefghijklmnopqrstuvwxyz01234",
    nonce: NONCE, ciphertext: CIPHER, signature: SIG,
  }, over);
}

function norm(s) {
  return s
    .replace(/"(id|roomId|participantId|senderId|inviteId|digest)":"[^"]*"/g, '"$1":"X"')
    .replace(/"(sessionToken|sessionTokenHash)":"[^"]*"/g, '"$1":"X"')
    .replace(/"(createdAt|expiresAt|joinedAt|sentAt|usedAt)":("[^"]*"|[0-9]+)/g, '"$1":"TS"');
}

async function call(method, path, body, token) {
  const headers = { "content-type": "application/json" };
  if (token) headers.authorization = "Bearer " + token;
  return fetch(BASE + path, {
    method,
    headers,
    body: body === undefined ? undefined : JSON.stringify(body),
  });
}

async function show(label, res) {
  const text = await res.text();
  let parsed = null;
  try { parsed = JSON.parse(text); } catch { /* raw text */ }
  console.log(label + ": " + res.status + " " + norm(parsed ? JSON.stringify(parsed) : text));
  return parsed;
}

const health = await show("health", await call("GET", "/health"));
await show("room-nokey", await call("POST", "/rooms", { participantName: "alice" }));

const room = await show("room", await call("POST", "/rooms", { participantName: "alice", signingPublicKey: KEY }));
console.log("room-fields: " + Object.keys(room).sort().join("|"));

await show("state-1", await call("GET", "/rooms/" + room.roomId + "/state", undefined, room.sessionToken));
await show("state-notoken", await call("GET", "/rooms/" + room.roomId + "/state"));
await show("state-ghost", await call("GET", "/rooms/ghostroom1234/state", undefined, room.sessionToken));
await show("msg-badkey", await call("POST", "/rooms/" + room.roomId + "/messages", message({ keyVersion: 9 }), room.sessionToken));

const msg1 = await show("msg-1", await call("POST", "/rooms/" + room.roomId + "/messages", message({ messageIndex: 1 }), room.sessionToken));
await show("msg-replay", await call("POST", "/rooms/" + room.roomId + "/messages", message({ messageIndex: 1 }), room.sessionToken));
const msg2 = await show("msg-2", await call("POST", "/rooms/" + room.roomId + "/messages", message({ messageIndex: 2, ciphertext: "ciphertext-2_zyxwvutsrqponmlkjihgfedca9876543" }), room.sessionToken));

const page = await show("state-after", await call("GET", "/rooms/" + room.roomId + "/state?after=" + msg1.message.id, undefined, room.sessionToken));
console.log("page-len: " + page.messages.length + " " + (page.messages[0].id === msg2.message.id ? "next" : "?"));

await show("invite-notoken", await call("POST", "/rooms/" + room.roomId + "/invites", {}, room.sessionToken));
await show("invite", await call("POST", "/rooms/" + room.roomId + "/invites", { inviteToken: INVITE_TOKEN }, room.sessionToken));
await show("invite-ghost", await call("POST", "/rooms/ghostroom1234/invites", { inviteToken: INVITE_TOKEN }, room.sessionToken));

const join = await show("join", await call("POST", "/rooms/" + room.roomId + "/join", { inviteToken: INVITE_TOKEN, participantName: "bob", signingPublicKey: KEY }));
await show("join-reuse", await call("POST", "/rooms/" + room.roomId + "/join", { inviteToken: INVITE_TOKEN, participantName: "mallory", signingPublicKey: KEY }));
await show("join-unknown", await call("POST", "/rooms/" + room.roomId + "/join", { inviteToken: "unknown-invite-token-99", participantName: "eve", signingPublicKey: KEY }));
await show("join-short", await call("POST", "/rooms/" + room.roomId + "/join", { inviteToken: "shorttok", participantName: "shorty", signingPublicKey: KEY }));

await show("msg-bob", await call("POST", "/rooms/" + room.roomId + "/messages", message({ messageIndex: 3, nonce: "nonce-bob-1234567890abcdef", ciphertext: "ciphertext-bb_bcdefghijklmnopqrstuvwxyz01234" }), join.sessionToken));
await show("state-badtoken", await call("GET", "/rooms/" + room.roomId + "/state", undefined, "not-a-real-session-token-xyz"));

const s2 = await show("state-2", await call("GET", "/rooms/" + room.roomId + "/state", undefined, room.sessionToken));
console.log("state2-counts: " + s2.messages.length + " " + s2.participants.length + " " + Object.keys(s2).sort().join("|"));

await show("burn-ghost", await call("POST", "/rooms/ghostroom1234/burn", undefined, room.sessionToken));
await show("burn", await call("POST", "/rooms/" + room.roomId + "/burn", undefined, room.sessionToken));
await show("state-afterburn", await call("GET", "/rooms/" + room.roomId + "/state", undefined, room.sessionToken));

process.exit(0);
