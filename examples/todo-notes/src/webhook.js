// Webhook verification — the shape GitHub/Stripe send: an HMAC-SHA256
// signature in `X-Signature: sha256=<hex>` over the raw body. The body is
// not logged; an invalid signature gets a 401 and stores nothing.

import { createHmac, timingSafeEqual } from "node:crypto";

export function signatureOk(rawBody, header, secret) {
  if (typeof header !== "string" || !header.startsWith("sha256=")) return false;
  const expected = createHmac("sha256", secret).update(rawBody).digest("hex");
  const given = header.slice("sha256=".length);
  if (given.length !== expected.length) return false;
  return timingSafeEqual(Buffer.from(given, "utf8"), Buffer.from(expected, "utf8"));
}

// The idempotency key for at-least-once delivery: `${event}:${id}` when the
// provider sends one (Stripe does). Without an id there is nothing safe to
// dedupe on, so we don't pretend to.
export function idempotencyKey(parsed) {
  return typeof parsed.id === "string" && parsed.id.length > 0
    ? `${parsed.event}:${parsed.id}`
    : null;
}
