// ../mikrotext/src/domain/entities/Room.ts
function getPublicParticipants(room) {
  return [...room.participants.values()].map(({ sessionTokenHash: _sessionTokenHash, ...rest }) => ({
    ...rest
  }));
}

// ../mikrotext/src/domain/errors/MikroTextError.ts
var MikroTextError = class extends Error {
  status;
  code;
  constructor(message, status = 400, code = "BAD_REQUEST") {
    super(message);
    this.name = "MikroTextError";
    this.status = status;
    this.code = code;
  }
};

// ../mikrotext/src/domain/policies/roomPolicy.ts
var DEFAULT_TTL_MS = 60 * 60 * 1e3;
var MIN_TTL_MS = 60 * 1e3;
var MAX_TTL_MS = 24 * 60 * 60 * 1e3;
var MAX_NAME_LENGTH = 48;
var MAX_CIPHERTEXT_LENGTH = 32768;
var MAX_SIGNATURE_LENGTH = 512;
var MAX_PARTICIPANTS_PER_ROOM = 16;
var MAX_INVITES_PER_ROOM = 64;
var MAX_MESSAGES_PER_ROOM = 1e3;
var MAX_MESSAGES_PER_MINUTE = 120;
var MAX_MESSAGES_PER_PARTICIPANT_PER_MINUTE = 40;
var CURRENT_KEY_VERSION = 3;
var MAX_CHAIN_ID_LENGTH = 128;
var MAX_CHAIN_KEY_CIPHERTEXT_LENGTH = 512;
var BASE64URL_PATTERN = /^[A-Za-z0-9_-]+$/;

// ../mikrotext/src/domain/services/messageEnvelope.ts
import { createHash } from "node:crypto";

// ../mikrotext/src/domain/services/roomValidation.ts
function sanitizeParticipantName(participantName) {
  const name = `${participantName || ""}`.trim().replace(/\s+/g, " ");
  if (!name) return "Unknown Guest";
  return name.slice(0, MAX_NAME_LENGTH);
}
function assertSecret(value, label) {
  if (!value || typeof value !== "string") throw new MikroTextError(`${label} is required`);
  if (value.length < 16) throw new MikroTextError(`${label} is too short`);
  if (value.length > 256) throw new MikroTextError(`${label} is too long`);
  if (!BASE64URL_PATTERN.test(value)) throw new MikroTextError(`${label} is invalid`);
  return value;
}
function assertBase64Url(value, label, maxLength) {
  if (!value || typeof value !== "string") throw new MikroTextError(`${label} is required`);
  if (value.length > maxLength) throw new MikroTextError(`${label} is too large`, 413, "TOO_LARGE");
  if (!BASE64URL_PATTERN.test(value)) throw new MikroTextError(`${label} is invalid`);
  return value;
}
function assertPublicSigningKey(value) {
  if (!value || typeof value !== "object") throw new MikroTextError("Signing public key is required");
  if (value.kty !== "EC" || value.crv !== "P-256")
    throw new MikroTextError("Signing public key is invalid");
  if (!isP256Coordinate(value.x) || !isP256Coordinate(value.y))
    throw new MikroTextError("Signing public key is invalid");
  return {
    kty: "EC",
    crv: "P-256",
    x: value.x,
    y: value.y,
    ext: true,
    key_ops: ["verify"]
  };
}
function isP256Coordinate(value) {
  return typeof value === "string" && value.length >= 32 && value.length <= 64 && BASE64URL_PATTERN.test(value);
}

// ../mikrotext/src/domain/services/messageEnvelope.ts
function normalizeMessageFields(request) {
  if (request.keyVersion !== CURRENT_KEY_VERSION)
    throw new MikroTextError("Message key version is unsupported");
  const messageIndex = request.messageIndex;
  if (typeof messageIndex !== "number" || !Number.isInteger(messageIndex) || messageIndex < 0 || messageIndex > Number.MAX_SAFE_INTEGER) {
    throw new MikroTextError("Message index is invalid");
  }
  return {
    keyVersion: CURRENT_KEY_VERSION,
    chainId: assertBase64Url(request.chainId, "Chain ID", MAX_CHAIN_ID_LENGTH),
    messageIndex,
    chainKeyNonce: assertBase64Url(request.chainKeyNonce, "Chain key nonce", 256),
    chainKeyCiphertext: assertBase64Url(
      request.chainKeyCiphertext,
      "Chain key ciphertext",
      MAX_CHAIN_KEY_CIPHERTEXT_LENGTH
    )
  };
}
function createMessageDigest(senderId, message) {
  return createHash("sha256").update(
    JSON.stringify({
      senderId,
      keyVersion: message.keyVersion,
      chainId: message.chainId,
      messageIndex: message.messageIndex,
      chainKeyNonce: message.chainKeyNonce,
      chainKeyCiphertext: message.chainKeyCiphertext,
      nonce: message.nonce,
      ciphertext: message.ciphertext,
      signature: message.signature
    })
  ).digest("base64url");
}

// ../mikrotext/src/shared/math.ts
function clamp(value, min, max) {
  return Math.min(Math.max(value, min), max);
}

// ../mikrotext/src/shared/secrets.ts
import { createHash as createHash2, randomBytes, timingSafeEqual } from "node:crypto";
function createId() {
  return randomBytes(12).toString("base64url");
}
function createSecret() {
  return randomBytes(32).toString("base64url");
}
function hashSecret(secret) {
  return createHash2("sha256").update(secret).digest("base64url");
}
function constantTimeEqual(left, right) {
  const leftBuffer = Buffer.from(left);
  const rightBuffer = Buffer.from(right);
  if (leftBuffer.length !== rightBuffer.length) return false;
  return timingSafeEqual(leftBuffer, rightBuffer);
}

// ../mikrotext/src/shared/time.ts
function toIso(timestamp) {
  return new Date(timestamp).toISOString();
}

// ../mikrotext/src/application/services/MikroText.ts
var MikroText = class {
  rooms = /* @__PURE__ */ new Map();
  defaultTtlMs;
  maxTtlMs;
  now;
  constructor(options = {}) {
    this.defaultTtlMs = options.defaultTtlMs || DEFAULT_TTL_MS;
    this.maxTtlMs = options.maxTtlMs || MAX_TTL_MS;
    this.now = options.now || Date.now;
  }
  createRoom(request = {}) {
    this.cleanupExpired();
    const now = this.now();
    const ttlMs = this.resolveTtl(request.ttlMs);
    const roomId = createId();
    const createdAt = toIso(now);
    const expiresAt = toIso(now + ttlMs);
    const participant = this.createParticipant(
      request.participantName,
      request.signingPublicKey,
      now
    );
    const room = {
      id: roomId,
      createdAt,
      expiresAt,
      ttlMs,
      participants: /* @__PURE__ */ new Map([[participant.publicParticipant.id, participant.storedParticipant]]),
      invites: /* @__PURE__ */ new Map(),
      messages: [],
      messageTimestamps: [],
      participantMessageTimestamps: /* @__PURE__ */ new Map(),
      messageDigests: /* @__PURE__ */ new Set()
    };
    this.rooms.set(roomId, room);
    return {
      roomId,
      participantId: participant.publicParticipant.id,
      sessionToken: participant.sessionToken,
      expiresAt,
      participants: [participant.publicParticipant]
    };
  }
  createInvite(roomId, sessionToken, inviteToken) {
    const room = this.authorize(roomId, sessionToken);
    const cleanInviteToken = assertSecret(inviteToken, "Invite token");
    const tokenHash = hashSecret(cleanInviteToken);
    if (room.invites.size >= MAX_INVITES_PER_ROOM)
      throw new MikroTextError("Too many invites", 429, "TOO_MANY_INVITES");
    for (const invite2 of room.invites.values()) {
      if (constantTimeEqual(invite2.tokenHash, tokenHash))
        throw new MikroTextError("Invite token already exists", 409, "INVITE_EXISTS");
    }
    const now = this.now();
    const invite = {
      id: createId(),
      tokenHash,
      createdAt: toIso(now),
      expiresAt: room.expiresAt
    };
    room.invites.set(invite.id, invite);
    return {
      inviteId: invite.id,
      expiresAt: invite.expiresAt
    };
  }
  joinRoom(roomId, request = {}) {
    this.cleanupExpired();
    const room = this.getActiveRoom(roomId);
    if (room.participants.size >= MAX_PARTICIPANTS_PER_ROOM)
      throw new MikroTextError("Room is full", 409, "ROOM_FULL");
    const inviteToken = assertSecret(request.inviteToken, "Invite token");
    const invite = this.getUsableInvite(room, inviteToken);
    const now = this.now();
    const participant = this.createParticipant(
      request.participantName,
      request.signingPublicKey,
      now
    );
    invite.usedAt = toIso(now);
    room.participants.set(participant.publicParticipant.id, participant.storedParticipant);
    return {
      roomId: room.id,
      participantId: participant.publicParticipant.id,
      sessionToken: participant.sessionToken,
      expiresAt: room.expiresAt,
      participants: getPublicParticipants(room)
    };
  }
  getState(roomId, sessionToken, afterMessageId) {
    const room = this.authorize(roomId, sessionToken);
    this.removeExpiredMessages(room);
    const afterIndex = afterMessageId ? room.messages.findIndex((message) => message.id === afterMessageId) : -1;
    const messages = afterIndex >= 0 ? room.messages.slice(afterIndex + 1) : room.messages;
    return {
      roomId: room.id,
      expiresAt: room.expiresAt,
      participants: getPublicParticipants(room),
      messages
    };
  }
  addMessage(roomId, sessionToken, request = {}) {
    const room = this.authorize(roomId, sessionToken);
    const participant = this.findParticipantBySessionToken(room, sessionToken);
    if (!participant) throw new MikroTextError("Unauthorized", 401, "UNAUTHORIZED");
    const messageFields = normalizeMessageFields(request);
    const nonce = assertBase64Url(request.nonce, "Nonce", 256);
    const ciphertext = assertBase64Url(request.ciphertext, "Ciphertext", MAX_CIPHERTEXT_LENGTH);
    const signature = assertBase64Url(request.signature, "Signature", MAX_SIGNATURE_LENGTH);
    const now = this.now();
    this.assertMessageRate(room, participant.id, now);
    const digest = createMessageDigest(participant.id, {
      ...messageFields,
      nonce,
      ciphertext,
      signature
    });
    if (room.messageDigests.has(digest))
      throw new MikroTextError("Message already relayed", 409, "MESSAGE_REPLAYED");
    const message = {
      id: createId(),
      roomId: room.id,
      senderId: participant.id,
      ...messageFields,
      nonce,
      ciphertext,
      signature,
      createdAt: toIso(now),
      expiresAt: toIso(Math.min(Date.parse(room.expiresAt), now + room.ttlMs))
    };
    if (room.messages.length >= MAX_MESSAGES_PER_ROOM) {
      const removed = room.messages.shift();
      if (removed) room.messageDigests.delete(createMessageDigest(removed.senderId, removed));
    }
    room.messages.push(message);
    room.messageDigests.add(digest);
    room.messageTimestamps.push(now);
    room.participantMessageTimestamps.set(participant.id, [
      ...room.participantMessageTimestamps.get(participant.id) || [],
      now
    ]);
    return message;
  }
  burnRoom(roomId, sessionToken) {
    this.authorize(roomId, sessionToken);
    this.rooms.delete(roomId);
    return { success: true };
  }
  cleanupExpired() {
    const now = this.now();
    for (const [roomId, room] of this.rooms) {
      if (Date.parse(room.expiresAt) <= now) {
        this.rooms.delete(roomId);
        continue;
      }
      this.removeExpiredMessages(room);
    }
  }
  authorize(roomId, sessionToken) {
    this.cleanupExpired();
    const cleanSessionToken = assertSecret(sessionToken, "Session token");
    const room = this.getActiveRoom(roomId);
    const participant = this.findParticipantBySessionToken(room, cleanSessionToken);
    if (!participant) throw new MikroTextError("Unauthorized", 401, "UNAUTHORIZED");
    return room;
  }
  getActiveRoom(roomId) {
    const room = this.rooms.get(roomId);
    if (!room) throw new MikroTextError("Room not found", 404, "ROOM_NOT_FOUND");
    if (Date.parse(room.expiresAt) <= this.now()) {
      this.rooms.delete(roomId);
      throw new MikroTextError("Room expired", 410, "ROOM_EXPIRED");
    }
    return room;
  }
  getUsableInvite(room, inviteToken) {
    const tokenHash = hashSecret(inviteToken);
    for (const invite of room.invites.values()) {
      if (!constantTimeEqual(invite.tokenHash, tokenHash)) continue;
      if (invite.usedAt) throw new MikroTextError("Invite already used", 410, "INVITE_USED");
      if (Date.parse(invite.expiresAt) <= this.now())
        throw new MikroTextError("Invite expired", 410, "INVITE_EXPIRED");
      return invite;
    }
    throw new MikroTextError("Invite not found", 404, "INVITE_NOT_FOUND");
  }
  createParticipant(participantName, signingPublicKey, now) {
    const publicParticipant = {
      id: createId(),
      name: sanitizeParticipantName(participantName),
      joinedAt: toIso(now),
      signingPublicKey: assertPublicSigningKey(signingPublicKey)
    };
    const sessionToken = createSecret();
    return {
      publicParticipant,
      sessionToken,
      storedParticipant: {
        ...publicParticipant,
        sessionTokenHash: hashSecret(sessionToken)
      }
    };
  }
  findParticipantBySessionToken(room, sessionToken) {
    const sessionTokenHash = hashSecret(sessionToken);
    for (const participant of room.participants.values()) {
      if (constantTimeEqual(participant.sessionTokenHash, sessionTokenHash)) return participant;
    }
    return null;
  }
  resolveTtl(ttlMs) {
    if (ttlMs === void 0 || ttlMs === null)
      return clamp(this.defaultTtlMs, MIN_TTL_MS, this.maxTtlMs);
    if (!Number.isFinite(ttlMs)) throw new MikroTextError("TTL must be a number");
    return clamp(Math.trunc(ttlMs), MIN_TTL_MS, this.maxTtlMs);
  }
  removeExpiredMessages(room) {
    const now = this.now();
    room.messages = room.messages.filter((message) => Date.parse(message.expiresAt) > now);
    room.messageDigests = new Set(
      room.messages.map((message) => createMessageDigest(message.senderId, message))
    );
  }
  assertMessageRate(room, participantId, now) {
    const since = now - 6e4;
    room.messageTimestamps = room.messageTimestamps.filter((timestamp) => timestamp > since);
    const participantTimestamps = (room.participantMessageTimestamps.get(participantId) || []).filter(
      (timestamp) => timestamp > since
    );
    room.participantMessageTimestamps.set(participantId, participantTimestamps);
    if (room.messageTimestamps.length >= MAX_MESSAGES_PER_MINUTE)
      throw new MikroTextError("Too many messages", 429, "TOO_MANY_MESSAGES");
    if (participantTimestamps.length >= MAX_MESSAGES_PER_PARTICIPANT_PER_MINUTE)
      throw new MikroTextError("Too many messages", 429, "TOO_MANY_MESSAGES");
  }
};

// test/vendor/mikroserve.mjs
import { readFileSync as readFileSync2 } from "node:fs";
import http from "node:http";
import http2 from "node:http2";
import https from "node:https";
import { existsSync, readFileSync } from "node:fs";
import { URL } from "node:url";
var ValidationError = class extends Error {
  constructor(message) {
    super(message);
    this.name = "ValidationError";
    this.message = message || "Validation did not pass";
    this.cause = { statusCode: 400 };
  }
};
var MikroConf = class {
  config = {};
  options = [];
  validators = [];
  autoValidate = true;
  /**
   * @description Creates a new MikroConf instance.
   */
  constructor(options) {
    const configFilePath = options?.configFilePath;
    const args = options?.args || [];
    const configuration = options?.config || {};
    this.options = options?.options || [];
    this.validators = options?.validators || [];
    if (options?.autoValidate !== void 0) this.autoValidate = options.autoValidate;
    this.config = this.createConfig(configFilePath, args, configuration);
  }
  /**
   * @description Deep merges two objects.
   */
  deepMerge(target, source) {
    const result = { ...target };
    for (const key in source) {
      if (source[key] === void 0) continue;
      if (source[key] !== null && typeof source[key] === "object" && !Array.isArray(source[key]) && key in target && target[key] !== null && typeof target[key] === "object" && !Array.isArray(target[key])) {
        result[key] = this.deepMerge(target[key], source[key]);
      } else if (source[key] !== void 0) result[key] = source[key];
    }
    return result;
  }
  /**
   * @description Sets a value at a nested path in an object.
   */
  setValueAtPath(obj, path, value) {
    const parts = path.split(".");
    let current = obj;
    for (let i = 0; i < parts.length - 1; i++) {
      const part = parts[i];
      if (!(part in current) || current[part] === null) current[part] = {};
      else if (typeof current[part] !== "object") current[part] = {};
      current = current[part];
    }
    const lastPart = parts[parts.length - 1];
    current[lastPart] = value;
  }
  /**
   * @description Gets a value from a nested path in an object.
   */
  getValueAtPath(obj, path) {
    const parts = path.split(".");
    let current = obj;
    for (const part of parts) {
      if (current === void 0 || current === null) return void 0;
      current = current[part];
    }
    return current;
  }
  /**
   * @description Creates a configuration object by merging defaults, config file settings,
   * explicit input, and CLI arguments.
   */
  createConfig(configFilePath, args = [], configuration = {}) {
    const defaults2 = {};
    for (const option of this.options) {
      if (option.defaultValue !== void 0)
        this.setValueAtPath(defaults2, option.path, option.defaultValue);
    }
    let fileConfig = {};
    if (configFilePath && existsSync(configFilePath)) {
      try {
        const fileContent = readFileSync(configFilePath, "utf8");
        fileConfig = JSON.parse(fileContent);
        console.log(`Loaded configuration from ${configFilePath}`);
      } catch (error) {
        console.error(
          `Error reading config file: ${error instanceof Error ? error.message : String(error)}`
        );
      }
    }
    const cliConfig = this.parseCliArgs(args);
    let mergedConfig = this.deepMerge({}, defaults2);
    mergedConfig = this.deepMerge(mergedConfig, fileConfig);
    mergedConfig = this.deepMerge(mergedConfig, configuration);
    mergedConfig = this.deepMerge(mergedConfig, cliConfig);
    return mergedConfig;
  }
  /**
   * @description Parses command line arguments into a configuration object based on defined options.
   */
  parseCliArgs(args) {
    const cliConfig = {};
    let i = args[0]?.endsWith("node") || args[0]?.endsWith("node.exe") ? 2 : 0;
    while (i < args.length) {
      const arg = args[i++];
      const option = this.options.find((opt) => opt.flag === arg);
      if (option) {
        if (option.isFlag) {
          this.setValueAtPath(cliConfig, option.path, true);
        } else if (i < args.length && !args[i].startsWith("-")) {
          let value = args[i++];
          if (option.parser) {
            try {
              value = option.parser(value);
            } catch (error) {
              console.error(
                `Error parsing value for ${option.flag}: ${error instanceof Error ? error.message : String(error)}`
              );
              continue;
            }
          }
          if (option.validator) {
            const validationResult = option.validator(value);
            if (validationResult !== true && typeof validationResult === "string") {
              console.error(`Invalid value for ${option.flag}: ${validationResult}`);
              continue;
            }
            if (validationResult === false) {
              console.error(`Invalid value for ${option.flag}`);
              continue;
            }
          }
          this.setValueAtPath(cliConfig, option.path, value);
        } else {
          console.error(`Missing value for option ${arg}`);
        }
      }
    }
    return cliConfig;
  }
  /**
   * @description Validates the configuration against defined validators.
   */
  validate() {
    for (const validator of this.validators) {
      const value = this.getValueAtPath(this.config, validator.path);
      const result = validator.validator(value, this.config);
      if (result === false) throw new ValidationError(validator.message);
      if (typeof result === "string") throw new ValidationError(result);
    }
  }
  /**
   * @description Returns the complete configuration.
   * @returns The configuration object.
   */
  get() {
    if (this.autoValidate) this.validate();
    return this.config;
  }
  /**
   * @description Gets a specific configuration value by path.
   * @param path The dot-notation path to the configuration value.
   * @param defaultValue Optional default value if the path doesn't exist.
   */
  getValue(path, defaultValue) {
    const value = this.getValueAtPath(this.config, path);
    return value !== void 0 ? value : defaultValue;
  }
  /**
   * @description Sets a specific configuration value by path.
   * @param path The dot-notation path to set.
   * @param value The value to set.
   */
  setValue(path, value) {
    if (typeof value === "object" && value !== null && !Array.isArray(value)) {
      const currentValue = this.getValueAtPath(this.config, path) || {};
      if (typeof currentValue === "object" && !Array.isArray(currentValue)) {
        const mergedValue = this.deepMerge(currentValue, value);
        this.setValueAtPath(this.config, path, mergedValue);
        return;
      }
    }
    this.setValueAtPath(this.config, path, value);
  }
  /**
   * @description Generates help text based on the defined options.
   */
  getHelpText() {
    let help = "Available configuration options:\n\n";
    for (const option of this.options) {
      help += `${option.flag}${option.isFlag ? "" : " <value>"}
`;
      if (option.description) help += `  ${option.description}
`;
      if (option.defaultValue !== void 0)
        help += `  Default: ${JSON.stringify(option.defaultValue)}
`;
      help += "\n";
    }
    return help;
  }
};
var parsers = {
  /**
   * @description Parses a string to an integer.
   */
  int: (value) => {
    const trimmedValue = value.trim();
    if (!/^[+-]?\d+$/.test(trimmedValue)) throw new Error(`Cannot parse "${value}" as an integer`);
    const parsed = Number.parseInt(trimmedValue, 10);
    if (Number.isNaN(parsed)) throw new Error(`Cannot parse "${value}" as an integer`);
    return parsed;
  },
  /**
   * @description Parses a string to a float.
   */
  float: (value) => {
    const trimmedValue = value.trim();
    if (!/^[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?$/.test(trimmedValue)) {
      if (trimmedValue === "Infinity" || trimmedValue === "-Infinity")
        return trimmedValue === "Infinity" ? Number.POSITIVE_INFINITY : Number.NEGATIVE_INFINITY;
      throw new Error(`Cannot parse "${value}" as a number`);
    }
    const parsed = Number.parseFloat(trimmedValue);
    if (Number.isNaN(parsed)) throw new Error(`Cannot parse "${value}" as a number`);
    return parsed;
  },
  /**
   * @description Parses a string to a boolean.
   */
  boolean: (value) => {
    const lowerValue = value.trim().toLowerCase();
    if (["true", "yes", "1", "y"].includes(lowerValue)) return true;
    if (["false", "no", "0", "n"].includes(lowerValue)) return false;
    throw new Error(`Cannot parse "${value}" as a boolean`);
  },
  /**
   * @description Parses a comma-separated string to an array.
   */
  array: (value) => {
    return value.split(",").map((item) => item.trim());
  },
  /**
   * @description Parses a JSON string.
   */
  json: (value) => {
    try {
      return JSON.parse(value);
    } catch (_error) {
      throw new Error(`Cannot parse "${value}" as JSON`);
    }
  }
};
var RateLimiter = class {
  requests = /* @__PURE__ */ new Map();
  limit;
  windowMs;
  constructor(limit = 100, windowSeconds = 60) {
    this.limit = limit;
    this.windowMs = windowSeconds * 1e3;
    setInterval(() => this.cleanup(), this.windowMs);
  }
  getLimit() {
    return this.limit;
  }
  isAllowed(ip) {
    const now = Date.now();
    const key = ip || "unknown";
    let entry = this.requests.get(key);
    if (!entry || entry.resetTime < now) {
      entry = { count: 0, resetTime: now + this.windowMs };
      this.requests.set(key, entry);
    }
    entry.count++;
    return entry.count <= this.limit;
  }
  getRemainingRequests(ip) {
    const now = Date.now();
    const key = ip || "unknown";
    const entry = this.requests.get(key);
    if (!entry || entry.resetTime < now) return this.limit;
    return Math.max(0, this.limit - entry.count);
  }
  getResetTime(ip) {
    const now = Date.now();
    const key = ip || "unknown";
    const entry = this.requests.get(key);
    if (!entry || entry.resetTime < now)
      return Math.floor((now + this.windowMs) / 1e3);
    return Math.floor(entry.resetTime / 1e3);
  }
  cleanup() {
    const now = Date.now();
    for (const [key, entry] of this.requests.entries()) {
      if (entry.resetTime < now) this.requests.delete(key);
    }
  }
};
var Router = class {
  routes = [];
  globalMiddlewares = [];
  pathPatterns = /* @__PURE__ */ new Map();
  /**
   * @description Add a global middleware.
   */
  use(middleware) {
    this.globalMiddlewares.push(middleware);
    return this;
  }
  /**
   * @description Register a GET route.
   */
  get(path, ...handlers) {
    const handler = handlers.pop();
    return this.register("GET", path, handler, handlers);
  }
  /**
   * @description Register a POST route.
   */
  post(path, ...handlers) {
    const handler = handlers.pop();
    return this.register("POST", path, handler, handlers);
  }
  /**
   * @description Register a PUT route.
   */
  put(path, ...handlers) {
    const handler = handlers.pop();
    return this.register("PUT", path, handler, handlers);
  }
  /**
   * @description Register a DELETE route.
   */
  delete(path, ...handlers) {
    const handler = handlers.pop();
    return this.register("DELETE", path, handler, handlers);
  }
  /**
   * @description Register a PATCH route.
   */
  patch(path, ...handlers) {
    const handler = handlers.pop();
    return this.register("PATCH", path, handler, handlers);
  }
  /**
   * @description Register a route for any HTTP method.
   */
  any(path, ...handlers) {
    const handler = handlers.pop();
    const middlewares = handlers;
    this.register("GET", path, handler, middlewares);
    this.register("POST", path, handler, middlewares);
    this.register("PUT", path, handler, middlewares);
    this.register("DELETE", path, handler, middlewares);
    this.register("PATCH", path, handler, middlewares);
    this.register("OPTIONS", path, handler, middlewares);
    return this;
  }
  /**
   * @description Register an OPTIONS route.
   */
  options(path, ...handlers) {
    const handler = handlers.pop();
    return this.register("OPTIONS", path, handler, handlers);
  }
  /**
   * @description Match a request to a route.
   */
  match(method, path) {
    for (const route of this.routes) {
      if (route.method !== method) continue;
      const pathPattern = this.pathPatterns.get(route.path);
      if (!pathPattern) continue;
      const match = pathPattern.pattern.exec(path);
      if (!match) continue;
      const params = {};
      pathPattern.paramNames.forEach((name, index) => {
        params[name] = match[index + 1] || "";
      });
      return { route, params };
    }
    return null;
  }
  /**
   * @description Handle a request and find the matching route.
   */
  async handle(req, res) {
    const method = req.method || "GET";
    const url = new URL(req.url || "/", `http://${req.headers.host}`);
    const path = url.pathname;
    const matched = this.match(method, path);
    if (!matched) return null;
    const { route, params } = matched;
    const query = {};
    url.searchParams.forEach((value, key) => {
      query[key] = value;
    });
    const context = {
      req,
      res,
      params,
      query,
      // @ts-expect-error
      body: req.body || {},
      headers: req.headers,
      path,
      state: {},
      raw: () => res,
      binary: (content, contentType = "application/octet-stream", status = 200) => ({
        statusCode: status,
        body: content,
        headers: {
          "Content-Type": contentType,
          "Content-Length": content.length.toString()
        },
        isRaw: true
      }),
      text: (content, status = 200) => ({
        statusCode: status,
        body: content,
        headers: { "Content-Type": "text/plain" }
      }),
      form: (content, status = 200) => ({
        statusCode: status,
        body: content,
        headers: { "Content-Type": "application/x-www-form-urlencoded" }
      }),
      json: (content, status = 200) => ({
        statusCode: status,
        body: content,
        headers: { "Content-Type": "application/json" }
      }),
      html: (content, status = 200) => ({
        statusCode: status,
        body: content,
        headers: { "Content-Type": "text/html" }
      }),
      redirect: (url2, status = 302) => ({
        statusCode: status,
        body: null,
        headers: { Location: url2 }
      }),
      status: function(code) {
        return {
          raw: () => res,
          binary: (content, contentType = "application/octet-stream") => ({
            statusCode: code,
            body: content,
            headers: {
              "Content-Type": contentType,
              "Content-Length": content.length.toString()
            },
            isRaw: true
          }),
          text: (content) => ({
            statusCode: code,
            body: content,
            headers: { "Content-Type": "text/plain" }
          }),
          json: (data) => ({
            statusCode: code,
            body: data,
            headers: { "Content-Type": "application/json" }
          }),
          html: (content) => ({
            statusCode: code,
            body: content,
            headers: { "Content-Type": "text/html" }
          }),
          form: (content) => ({
            statusCode: code,
            body: content,
            headers: { "Content-Type": "application/x-www-form-urlencoded" }
          }),
          redirect: (url2, redirectStatus = 302) => ({
            statusCode: redirectStatus,
            body: null,
            headers: { Location: url2 }
          }),
          status: (updatedCode) => this.status(updatedCode)
        };
      }
    };
    const middlewares = [...this.globalMiddlewares, ...route.middlewares];
    return this.executeMiddlewareChain(context, middlewares, route.handler);
  }
  /**
   * @description Register a route with specified method.
   */
  register(method, path, handler, middlewares = []) {
    this.routes.push({ method, path, handler, middlewares });
    this.pathPatterns.set(path, this.createPathPattern(path));
    return this;
  }
  /**
   * @description Create a regex pattern for path matching.
   */
  createPathPattern(path) {
    const paramNames = [];
    let pattern = path.replace(/\/:[^/]+/g, (match) => {
      const paramName = match.slice(2);
      paramNames.push(paramName);
      return "/([^/]+)";
    });
    if (pattern.endsWith("/*")) {
      pattern = `${pattern.slice(0, -2)}(?:/(.*))?`;
      paramNames.push("wildcard");
    } else pattern = pattern.replace(/\/$/, "/?");
    return {
      pattern: new RegExp(`^${pattern}$`),
      paramNames
    };
  }
  /**
   * @description Execute middleware chain and final handler.
   */
  async executeMiddlewareChain(context, middlewares, finalHandler) {
    let currentIndex = 0;
    const next = async () => {
      if (currentIndex < middlewares.length) {
        const middleware = middlewares[currentIndex++];
        return middleware(context, next);
      }
      return finalHandler(context);
    };
    return next();
  }
};
var configDefaults = () => {
  return {
    port: Number(process.env.PORT) || 3e3,
    host: process.env.HOST || "0.0.0.0",
    useHttps: false,
    useHttp2: false,
    sslCert: "",
    sslKey: "",
    sslCa: "",
    debug: getTruthyValue(process.env.DEBUG) || false,
    maxBodySize: 1024 * 1024,
    // 1MB
    requestTimeout: 3e4,
    // 30 seconds
    rateLimit: {
      enabled: true,
      requestsPerMinute: 100
    },
    allowedDomains: ["*"]
  };
};
function getTruthyValue(value) {
  if (value === "true" || value === true) return true;
  return false;
}
var defaults = configDefaults();
var baseConfig = (options) => ({
  configFilePath: "mikroserve.config.json",
  args: process.argv,
  options: [
    { flag: "--port", path: "port", defaultValue: defaults.port },
    { flag: "--host", path: "host", defaultValue: defaults.host },
    {
      flag: "--https",
      path: "useHttps",
      defaultValue: defaults.useHttps,
      isFlag: true
    },
    {
      flag: "--http2",
      path: "useHttp2",
      defaultValue: defaults.useHttp2,
      isFlag: true
    },
    { flag: "--cert", path: "sslCert", defaultValue: defaults.sslCert },
    { flag: "--key", path: "sslKey", defaultValue: defaults.sslKey },
    { flag: "--ca", path: "sslCa", defaultValue: defaults.sslCa },
    {
      flag: "--ratelimit",
      path: "rateLimit.enabled",
      defaultValue: defaults.rateLimit.enabled,
      isFlag: true
    },
    {
      flag: "--rps",
      path: "rateLimit.requestsPerMinute",
      defaultValue: defaults.rateLimit.requestsPerMinute
    },
    {
      flag: "--allowed",
      path: "allowedDomains",
      defaultValue: defaults.allowedDomains,
      parser: parsers.array
    },
    {
      flag: "--debug",
      path: "debug",
      defaultValue: defaults.debug,
      isFlag: true
    },
    {
      flag: "--max-body-size",
      path: "maxBodySize",
      defaultValue: defaults.maxBodySize
    },
    {
      flag: "--request-timeout",
      path: "requestTimeout",
      defaultValue: defaults.requestTimeout
    }
  ],
  config: options
});
function parseMultipartFormData(body, contentType) {
  const boundaryMatch = contentType.match(/boundary=(?:"([^"]+)"|([^;]+))/i);
  if (!boundaryMatch) {
    throw new Error("Invalid multipart/form-data: missing boundary");
  }
  const boundary = boundaryMatch[1] || boundaryMatch[2];
  const boundaryBuffer = Buffer.from(`--${boundary}`);
  const endBoundaryBuffer = Buffer.from(`--${boundary}--`);
  const fields = {};
  const files = {};
  const parts = splitByBoundary(body, boundaryBuffer);
  for (const part of parts) {
    if (part.length === 0) continue;
    if (part.equals(endBoundaryBuffer.subarray(boundaryBuffer.length)))
      continue;
    const parsed = parsePart(part);
    if (!parsed) continue;
    const { name, filename, contentType: partContentType, data } = parsed;
    if (filename) {
      const file = {
        filename,
        contentType: partContentType || "application/octet-stream",
        data,
        size: data.length
      };
      if (files[name]) {
        if (Array.isArray(files[name])) {
          files[name].push(file);
        } else {
          files[name] = [files[name], file];
        }
      } else {
        files[name] = file;
      }
    } else {
      const value = data.toString("utf8");
      if (fields[name]) {
        if (Array.isArray(fields[name])) {
          fields[name].push(value);
        } else {
          fields[name] = [fields[name], value];
        }
      } else {
        fields[name] = value;
      }
    }
  }
  return { fields, files };
}
function splitByBoundary(buffer, boundary) {
  const parts = [];
  let start = 0;
  while (start < buffer.length) {
    const index = buffer.indexOf(boundary, start);
    if (index === -1) break;
    if (start !== index) {
      parts.push(buffer.subarray(start, index));
    }
    start = index + boundary.length;
    if (start < buffer.length && buffer[start] === 13 && buffer[start + 1] === 10) {
      start += 2;
    }
  }
  return parts;
}
function parsePart(part) {
  const doubleCRLF = Buffer.from("\r\n\r\n");
  const headerEndIndex = part.indexOf(doubleCRLF);
  if (headerEndIndex === -1) return null;
  const headersBuffer = part.subarray(0, headerEndIndex);
  const dataBuffer = part.subarray(headerEndIndex + 4);
  const headers = headersBuffer.toString("utf8");
  const headerLines = headers.split("\r\n");
  let disposition = "";
  let name = "";
  let filename;
  let contentType;
  for (const line of headerLines) {
    const lowerLine = line.toLowerCase();
    if (lowerLine.startsWith("content-disposition:")) {
      disposition = line.substring("content-disposition:".length).trim();
      const nameMatch = disposition.match(/name="([^"]+)"/);
      if (nameMatch) {
        name = nameMatch[1];
      }
      const filenameMatch = disposition.match(/filename="([^"]+)"/);
      if (filenameMatch) {
        filename = filenameMatch[1];
      }
    } else if (lowerLine.startsWith("content-type:")) {
      contentType = line.substring("content-type:".length).trim();
    }
  }
  if (!name) return null;
  let data = dataBuffer;
  if (data.length >= 2 && data[data.length - 2] === 13 && data[data.length - 1] === 10) {
    data = data.subarray(0, data.length - 2);
  }
  return { disposition, name, filename, contentType, data };
}
var MikroServe = class {
  config;
  rateLimiter;
  router;
  shutdownHandlers = [];
  /**
   * @description Creates a new MikroServe instance.
   */
  constructor(options) {
    const config = new MikroConf(
      baseConfig(options || {})
    ).get();
    if (config.debug) console.log("Using configuration:", config);
    this.config = config;
    this.router = new Router();
    const requestsPerMinute = config.rateLimit.requestsPerMinute || configDefaults().rateLimit.requestsPerMinute;
    this.rateLimiter = new RateLimiter(requestsPerMinute, 60);
    if (config.rateLimit.enabled === true)
      this.use(this.rateLimitMiddleware.bind(this));
  }
  /**
   * @description Register a global middleware.
   */
  use(middleware) {
    this.router.use(middleware);
    return this;
  }
  /**
   * @description Register a GET route.
   */
  get(path, ...handlers) {
    this.router.get(path, ...handlers);
    return this;
  }
  /**
   * @description Register a POST route.
   */
  post(path, ...handlers) {
    this.router.post(path, ...handlers);
    return this;
  }
  /**
   * @description Register a PUT route.
   */
  put(path, ...handlers) {
    this.router.put(path, ...handlers);
    return this;
  }
  /**
   * @description Register a DELETE route.
   */
  delete(path, ...handlers) {
    this.router.delete(path, ...handlers);
    return this;
  }
  /**
   * @description Register a PATCH route.
   */
  patch(path, ...handlers) {
    this.router.patch(path, ...handlers);
    return this;
  }
  /**
   * @description Register a route that responds to any HTTP method.
   */
  any(path, ...handlers) {
    this.router.any(path, ...handlers);
    return this;
  }
  /**
   * @description Register an OPTIONS route.
   */
  options(path, ...handlers) {
    this.router.options(path, ...handlers);
    return this;
  }
  /**
   * @description Creates an HTTP/HTTPS server, sets up graceful shutdown, and starts listening.
   */
  start() {
    const server = this.createServer();
    const { port: port2, host: host2 } = this.config;
    this.setupGracefulShutdown(server);
    server.listen(port2, host2, () => {
      const address = server.address();
      const protocol = this.config.useHttps || this.config.useHttp2 ? "https" : "http";
      console.log(
        `MikroServe running at ${protocol}://${address.address !== "::" ? address.address : "localhost"}:${address.port}`
      );
    });
    return server;
  }
  /**
   * @description Creates and configures a server instance without starting it.
   */
  createServer() {
    const boundRequestHandler = this.requestHandler.bind(this);
    if (this.config.useHttp2) {
      if (!this.config.sslCert || !this.config.sslKey)
        throw new Error(
          "SSL certificate and key paths are required when useHttp2 is true"
        );
      try {
        const httpsOptions = {
          key: readFileSync2(this.config.sslKey),
          cert: readFileSync2(this.config.sslCert),
          ...this.config.sslCa ? { ca: readFileSync2(this.config.sslCa) } : {}
        };
        return http2.createSecureServer(httpsOptions, boundRequestHandler);
      } catch (error) {
        if (error.message.includes("key values mismatch"))
          throw new Error(
            `SSL certificate and key do not match: ${error.message}`
          );
        throw error;
      }
    } else if (this.config.useHttps) {
      if (!this.config.sslCert || !this.config.sslKey)
        throw new Error(
          "SSL certificate and key paths are required when useHttps is true"
        );
      try {
        const httpsOptions = {
          key: readFileSync2(this.config.sslKey),
          cert: readFileSync2(this.config.sslCert),
          ...this.config.sslCa ? { ca: readFileSync2(this.config.sslCa) } : {}
        };
        return https.createServer(httpsOptions, boundRequestHandler);
      } catch (error) {
        if (error.message.includes("key values mismatch"))
          throw new Error(
            `SSL certificate and key do not match: ${error.message}`
          );
        throw error;
      }
    }
    return http.createServer(boundRequestHandler);
  }
  /**
   * @description Rate limiting middleware.
   */
  async rateLimitMiddleware(context, next) {
    const ip = context.req.socket.remoteAddress || "unknown";
    context.res.setHeader(
      "X-RateLimit-Limit",
      this.rateLimiter.getLimit().toString()
    );
    context.res.setHeader(
      "X-RateLimit-Remaining",
      this.rateLimiter.getRemainingRequests(ip).toString()
    );
    context.res.setHeader(
      "X-RateLimit-Reset",
      this.rateLimiter.getResetTime(ip).toString()
    );
    if (!this.rateLimiter.isAllowed(ip)) {
      return {
        statusCode: 429,
        body: {
          error: "Too Many Requests",
          message: "Rate limit exceeded, please try again later"
        },
        headers: { "Content-Type": "application/json" }
      };
    }
    return next();
  }
  /**
   * @description Request handler for HTTP and HTTPS servers.
   */
  async requestHandler(req, res) {
    const start = Date.now();
    const method = req.method || "UNKNOWN";
    const url = req.url || "/unknown";
    const isDebug = this.config.debug;
    try {
      this.setCorsHeaders(res, req);
      this.setSecurityHeaders(res, this.config.useHttps);
      if (isDebug) console.log(`${method} ${url}`);
      if (req.method === "OPTIONS") {
        if (res instanceof http.ServerResponse) {
          res.statusCode = 204;
          res.end();
        } else {
          const h2Res = res;
          h2Res.writeHead(204);
          h2Res.end();
        }
        return;
      }
      try {
        req.body = await this.parseBody(req);
      } catch (error) {
        if (isDebug) console.error("Body parsing error:", error.message);
        return this.respond(res, {
          statusCode: 400,
          body: {
            error: "Bad Request",
            message: error.message
          }
        });
      }
      const result = await this.router.handle(req, res);
      if (result) {
        if (result._handled) return;
        return this.respond(res, result);
      }
      return this.respond(res, {
        statusCode: 404,
        body: {
          error: "Not Found",
          message: "The requested endpoint does not exist"
        }
      });
    } catch (error) {
      console.error("Server error:", error);
      return this.respond(res, {
        statusCode: 500,
        body: {
          error: "Internal Server Error",
          message: isDebug ? error.message : "An unexpected error occurred"
        }
      });
    } finally {
      if (isDebug) this.logDuration(start, method, url);
    }
  }
  /**
   * @description Writes out a clean log to represent the duration of the request.
   */
  logDuration(start, method, url) {
    const duration = Date.now() - start;
    console.log(`${method} ${url} completed in ${duration}ms`);
  }
  /**
   * @description Parses the request body based on content type.
   */
  async parseBody(req) {
    return new Promise((resolve, reject) => {
      const bodyChunks = [];
      let bodySize = 0;
      const maxBodySize = this.config.maxBodySize;
      let settled = false;
      let timeoutId = null;
      const isDebug = this.config.debug;
      const contentType = req.headers["content-type"] || "";
      if (isDebug) {
        console.log("Content-Type:", contentType);
      }
      if (this.config.requestTimeout > 0) {
        timeoutId = setTimeout(() => {
          if (!settled) {
            settled = true;
            if (isDebug) console.log("Request timeout exceeded");
            reject(new Error("Request timeout"));
          }
        }, this.config.requestTimeout);
      }
      const cleanup = () => {
        if (timeoutId) {
          clearTimeout(timeoutId);
          timeoutId = null;
        }
      };
      req.on("data", (chunk) => {
        if (settled) {
          return;
        }
        bodySize += chunk.length;
        if (isDebug)
          console.log(
            `Received chunk: ${chunk.length} bytes, total size: ${bodySize}`
          );
        if (bodySize > maxBodySize) {
          settled = true;
          cleanup();
          if (isDebug)
            console.log(
              `Body size exceeded limit: ${bodySize} > ${maxBodySize}`
            );
          reject(new Error("Request body too large"));
          return;
        }
        bodyChunks.push(chunk);
      });
      req.on("end", () => {
        if (settled) return;
        settled = true;
        cleanup();
        if (isDebug) console.log(`Request body complete: ${bodySize} bytes`);
        try {
          if (bodyChunks.length > 0) {
            const bodyBuffer = Buffer.concat(bodyChunks);
            if (contentType.includes("application/json")) {
              try {
                const bodyString = bodyBuffer.toString("utf8");
                resolve(JSON.parse(bodyString));
              } catch (error) {
                reject(
                  new Error(`Invalid JSON in request body: ${error.message}`)
                );
              }
            } else if (contentType.includes("application/x-www-form-urlencoded")) {
              const bodyString = bodyBuffer.toString("utf8");
              const formData = {};
              new URLSearchParams(bodyString).forEach((value, key) => {
                formData[key] = value;
              });
              resolve(formData);
            } else if (contentType.includes("multipart/form-data")) {
              try {
                const parsed = parseMultipartFormData(bodyBuffer, contentType);
                resolve(parsed);
              } catch (error) {
                reject(
                  new Error(`Invalid multipart form data: ${error.message}`)
                );
              }
            } else if (this.isBinaryContentType(contentType)) {
              resolve(bodyBuffer);
            } else {
              resolve(bodyBuffer.toString("utf8"));
            }
          } else {
            resolve({});
          }
        } catch (error) {
          reject(new Error(`Invalid request body: ${error}`));
        }
      });
      req.on("error", (error) => {
        if (!settled) {
          settled = true;
          cleanup();
          reject(new Error(`Error reading request body: ${error.message}`));
        }
      });
      req.on("close", () => {
        cleanup();
      });
    });
  }
  /**
   * @description Checks if a content type is binary.
   */
  isBinaryContentType(contentType) {
    const binaryTypes = [
      "application/octet-stream",
      "application/pdf",
      "application/zip",
      "application/gzip",
      "application/x-tar",
      "application/x-rar-compressed",
      "application/x-7z-compressed",
      "image/",
      "video/",
      "audio/",
      "application/vnd.ms-excel",
      "application/vnd.openxmlformats-officedocument",
      "application/msword",
      "application/vnd.ms-powerpoint"
    ];
    return binaryTypes.some((type) => contentType.includes(type));
  }
  /**
   * @description CORS middleware.
   */
  setCorsHeaders(res, req) {
    const origin = req.headers.origin;
    const { allowedDomains: allowedDomains2 = ["*"] } = this.config;
    if (!origin || allowedDomains2.length === 0)
      res.setHeader("Access-Control-Allow-Origin", "*");
    else if (allowedDomains2.includes("*"))
      res.setHeader("Access-Control-Allow-Origin", "*");
    else if (allowedDomains2.includes(origin)) {
      res.setHeader("Access-Control-Allow-Origin", origin);
      res.setHeader("Vary", "Origin");
    }
    res.setHeader(
      "Access-Control-Allow-Methods",
      "GET, POST, PUT, DELETE, PATCH, OPTIONS"
    );
    res.setHeader(
      "Access-Control-Allow-Headers",
      "Content-Type, Authorization"
    );
    res.setHeader("Access-Control-Max-Age", "86400");
  }
  /**
   * @description Set security headers.
   */
  setSecurityHeaders(res, isHttps = false) {
    const securityHeaders = {
      "X-Content-Type-Options": "nosniff",
      "X-Frame-Options": "DENY",
      "Content-Security-Policy": "default-src 'self'; script-src 'self'; object-src 'none'",
      "X-XSS-Protection": "1; mode=block"
    };
    if (isHttps || this.config.useHttp2)
      securityHeaders["Strict-Transport-Security"] = "max-age=31536000; includeSubDomains";
    if (res instanceof http.ServerResponse) {
      Object.entries(securityHeaders).forEach(([name, value]) => {
        res.setHeader(name, value);
      });
    } else {
      const h2Res = res;
      Object.entries(securityHeaders).forEach(([name, value]) => {
        h2Res.setHeader(name, value);
      });
    }
  }
  /**
   * @description Sends a response with appropriate headers.
   */
  respond(res, response) {
    const headers = {
      ...response.headers || {}
    };
    const hasWriteHead = (res2) => {
      return typeof res2.writeHead === "function" && typeof res2.end === "function";
    };
    if (hasWriteHead(res)) {
      res.writeHead(response.statusCode, headers);
      if (response.body === null || response.body === void 0) res.end();
      else if (response.isRaw) res.end(response.body);
      else if (typeof response.body === "string") res.end(response.body);
      else res.end(JSON.stringify(response.body));
    } else {
      console.warn(
        "Unexpected response object type without writeHead/end methods"
      );
      res.writeHead?.(response.statusCode, headers);
      if (response.body === null || response.body === void 0)
        res.end?.();
      else if (response.isRaw) res.end?.(response.body);
      else if (typeof response.body === "string")
        res.end?.(response.body);
      else res.end?.(JSON.stringify(response.body));
    }
  }
  /**
   * @description Sets up graceful shutdown handlers for a server.
   */
  setupGracefulShutdown(server) {
    const shutdown = (error) => {
      console.log("Shutting down MikroServe server...");
      if (error) console.error("Error:", error);
      this.cleanupShutdownHandlers();
      server.close(() => {
        console.log("Server closed successfully");
        if (process.env.NODE_ENV !== "test" && process.env.VITEST !== "true") {
          setImmediate(() => process.exit(error ? 1 : 0));
        }
      });
    };
    const sigintHandler = () => shutdown();
    const sigtermHandler = () => shutdown();
    const uncaughtExceptionHandler = (error) => shutdown(error);
    const unhandledRejectionHandler = (error) => shutdown(error);
    this.shutdownHandlers = [
      sigintHandler,
      sigtermHandler,
      uncaughtExceptionHandler,
      unhandledRejectionHandler
    ];
    process.on("SIGINT", sigintHandler);
    process.on("SIGTERM", sigtermHandler);
    process.on("uncaughtException", uncaughtExceptionHandler);
    process.on("unhandledRejection", unhandledRejectionHandler);
  }
  /**
   * @description Cleans up shutdown event listeners to prevent memory leaks.
   */
  cleanupShutdownHandlers() {
    if (this.shutdownHandlers.length > 0) {
      const [
        sigintHandler,
        sigtermHandler,
        uncaughtExceptionHandler,
        unhandledRejectionHandler
      ] = this.shutdownHandlers;
      process.removeListener("SIGINT", sigintHandler);
      process.removeListener("SIGTERM", sigtermHandler);
      process.removeListener("uncaughtException", uncaughtExceptionHandler);
      process.removeListener("unhandledRejection", unhandledRejectionHandler);
      this.shutdownHandlers = [];
    }
  }
};

// ../mikrotext/src/infrastructure/http/AppServer.ts
function startServer(options = {}) {
  const text = options.text || new MikroText();
  const server = new MikroServe(options.config);
  server.use(async (_c, next) => {
    const response = await next();
    return {
      ...response,
      headers: {
        "Cache-Control": "no-store",
        "Cross-Origin-Opener-Policy": "same-origin",
        "Permissions-Policy": "camera=(), microphone=(), geolocation=(), payment=(), usb=()",
        "Referrer-Policy": "no-referrer",
        ...response.headers
      }
    };
  });
  server.get("/health", async (c) => c.text("OK", 200));
  server.post("/rooms", async (c) => toResponse(c, () => text.createRoom(c.body), 201));
  server.post(
    "/rooms/:roomId/invites",
    async (c) => toResponse(c, () => text.createInvite(c.params.roomId, getBearerToken(c), c.body.inviteToken))
  );
  server.post(
    "/rooms/:roomId/join",
    async (c) => toResponse(c, () => text.joinRoom(c.params.roomId, c.body), 201)
  );
  server.get(
    "/rooms/:roomId/state",
    async (c) => toResponse(
      c,
      () => text.getState(c.params.roomId, getBearerToken(c), c.query.after || void 0)
    )
  );
  server.post(
    "/rooms/:roomId/messages",
    async (c) => toResponse(
      c,
      () => ({
        message: text.addMessage(c.params.roomId, getBearerToken(c), c.body)
      }),
      201
    )
  );
  server.post(
    "/rooms/:roomId/burn",
    async (c) => toResponse(c, () => text.burnRoom(c.params.roomId, getBearerToken(c)))
  );
  return server.start();
}
function getBearerToken(c) {
  const authorization = c.headers.authorization || "";
  if (Array.isArray(authorization)) return "";
  if (!authorization.startsWith("Bearer ")) return "";
  return authorization.slice("Bearer ".length).trim();
}
function toResponse(c, action, status = 200) {
  try {
    return c.json(action(), status);
  } catch (error) {
    if (error instanceof MikroTextError)
      return c.json({ error: error.message, code: error.code }, error.status);
    console.error("MikroText API error:", error);
    return c.json({ error: "Internal Server Error", code: "INTERNAL_SERVER_ERROR" }, 500);
  }
}

// ../mikrotext/src/index.ts
var port = Number.parseInt(process.env.PORT || "3000", 10);
var host = process.env.HOST || "127.0.0.1";
var allowedDomains = (process.env.ALLOWED_DOMAINS || "*").split(",").map((domain) => domain.trim()).filter(Boolean);
startServer({
  text: new MikroText({
    defaultTtlMs: Number.parseInt(process.env.DEFAULT_TTL_MS || "", 10) || void 0,
    maxTtlMs: Number.parseInt(process.env.MAX_TTL_MS || "", 10) || void 0
  }),
  config: {
    port,
    host,
    allowedDomains,
    maxBodySize: 64 * 1024,
    rateLimit: {
      enabled: true,
      requestsPerMinute: 240
    }
  }
});
