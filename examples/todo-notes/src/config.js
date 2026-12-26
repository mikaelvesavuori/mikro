// Environment configuration — the only place process.env is read.
// Anything malformed fails loudly at startup, before the port is bound.

export function loadConfig(env = process.env) {
  const host = env.HOST || "127.0.0.1";
  const port = Number(env.PORT || 4000);
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error(`PORT must be an integer between 1 and 65535 (got ${JSON.stringify(env.PORT)})`);
  }
  const dataFile = env.TODO_NOTES_DATA || "./todo-notes-data.json";
  // The default below is a demo constant, never a deployment secret.
  const webhookSecret = env.WEBHOOK_SECRET || "insecure-demo-secret";
  const maxBodyBytes = 16 * 1024; // constrained runtime, small payloads
  return { host, port, dataFile, webhookSecret, maxBodyBytes };
}
