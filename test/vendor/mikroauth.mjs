// ../mikroauth/src/MikroAuth.ts
import crypto2 from "node:crypto";
import { URL } from "node:url";

// test/vendor/mikroconf.mjs
import { existsSync, readFileSync } from "node:fs";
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

// ../mikroauth/src/JsonWebToken.ts
import crypto from "node:crypto";

// ../mikroauth/src/config/configDefaults.ts
var configDefaults = () => {
  const debug = getTruthyValue(process.env.DEBUG) || false;
  return {
    auth: {
      jwtSecret: process.env.AUTH_JWT_SECRET || "your-jwt-secret",
      magicLinkExpirySeconds: 15 * 60,
      // 15 minutes
      jwtExpirySeconds: 60 * 60,
      // 60 minutes
      refreshTokenExpirySeconds: 7 * 24 * 60 * 60,
      // 7 days
      maxActiveSessions: 3,
      appUrl: process.env.APP_URL || "http://localhost:3000",
      templates: null,
      debug
    },
    email: {
      emailSubject: "Your Secure Login Link",
      user: process.env.EMAIL_USER || "",
      host: process.env.EMAIL_HOST || "",
      password: process.env.EMAIL_PASSWORD || "",
      port: 465,
      secure: true,
      maxRetries: 2,
      debug
    },
    storage: {
      databaseDirectory: "mikroauth",
      encryptionKey: process.env.STORAGE_KEY || "",
      debug
    },
    server: {
      port: Number(process.env.PORT) || 3e3,
      host: process.env.HOST || "0.0.0.0",
      useHttps: false,
      useHttp2: false,
      sslCert: "",
      sslKey: "",
      sslCa: "",
      rateLimit: {
        enabled: true,
        requestsPerMinute: 100
      },
      allowedDomains: ["*"],
      debug
    }
  };
};
function getTruthyValue(value) {
  if (value === "true" || value === true) return true;
  return false;
}

// ../mikroauth/src/JsonWebToken.ts
var JsonWebToken = class {
  algorithm = "HS256";
  secret = "HS256";
  /**
   * @param secret Secret key used for signing tokens.
   */
  constructor(secret) {
    if (process.env.NODE_ENV === "production" && (!secret || secret.length < 32 || secret === configDefaults().auth.jwtSecret)) {
      throw new Error(
        "Production environment requires a strong JWT secret (min 32 chars)"
      );
    }
    this.secret = secret;
  }
  /**
   * @description Sign a payload and create a JWT token.
   * @param payload Data to encode in the token.
   * @param options Signing options.
   * @returns JWT token string.
   */
  sign(payload, options = {}) {
    const header = {
      alg: this.algorithm,
      typ: "JWT"
    };
    const now = Math.floor(Date.now() / 1e3);
    const claims = {
      ...payload,
      iat: now
      // Issued at
    };
    if (options.exp !== void 0) claims.exp = now + options.exp;
    if (options.notBefore !== void 0) claims.nbf = now + options.notBefore;
    if (options.issuer) claims.iss = options.issuer;
    if (options.audience) claims.aud = options.audience;
    if (options.subject) claims.sub = options.subject;
    if (options.jwtid) claims.jti = options.jwtid;
    const encodedHeader = this.base64UrlEncode(JSON.stringify(header));
    const encodedPayload = this.base64UrlEncode(JSON.stringify(claims));
    const dataToSign = `${encodedHeader}.${encodedPayload}`;
    const signature = this.createSignature(dataToSign);
    return `${dataToSign}.${signature}`;
  }
  /**
   * @description Verify a JWT token and return its payload.
   * @param token JWT token string.
   * @param options Verification options.
   * @returns Decoded payload.
   */
  verify(token, options = {}) {
    const decoded = this.decode(token);
    if (decoded.header.alg !== this.algorithm) {
      throw new Error(
        `Invalid algorithm. Expected ${this.algorithm}, got ${decoded.header.alg}`
      );
    }
    const [headerB64, payloadB64] = token.split(".");
    const dataToVerify = `${headerB64}.${payloadB64}`;
    const expectedSignature = this.createSignature(dataToVerify);
    if (expectedSignature !== decoded.signature)
      throw new Error("Invalid signature");
    const payload = decoded.payload;
    const now = Math.floor(Date.now() / 1e3);
    const clockTolerance = options.clockTolerance || 0;
    if (payload.exp !== void 0 && payload.exp + clockTolerance < now)
      throw new Error("Token expired");
    if (payload.nbf !== void 0 && payload.nbf - clockTolerance > now)
      throw new Error("Token not yet valid");
    if (options.issuer && payload.iss !== options.issuer)
      throw new Error("Invalid issuer");
    if (options.audience && payload.aud !== options.audience)
      throw new Error("Invalid audience");
    if (options.subject && payload.sub !== options.subject)
      throw new Error("Invalid subject");
    return payload;
  }
  /**
   * @description Decode a JWT token without verification.
   * @param token JWT token string.
   */
  decode(token) {
    const parts = token.split(".");
    if (parts.length !== 3) throw new Error("Invalid token format");
    try {
      const [headerB64, payloadB64, signature] = parts;
      const header = JSON.parse(this.base64UrlDecode(headerB64));
      const payload = JSON.parse(this.base64UrlDecode(payloadB64));
      return {
        header,
        payload,
        signature
      };
    } catch (_error) {
      throw new Error("Failed to decode token");
    }
  }
  /**
   * @description Create a signature for the given data using HMAC-SHA256.
   * @param data Data to sign.
   * @returns Base64Url encoded signature.
   */
  createSignature(data) {
    const signature = crypto.createHmac("sha256", this.secret).update(data).digest();
    return this.base64UrlEncode(signature);
  }
  /**
   * @description Encode data to Base64Url.
   * @param data String or Buffer to encode.
   */
  base64UrlEncode(data) {
    let buf;
    if (typeof data === "string") buf = Buffer.from(data);
    else buf = data;
    return buf.toString("base64").replace(/=/g, "").replace(/\+/g, "-").replace(/\//g, "_");
  }
  /**
   * @description Decode Base64Url to string.
   * @param str Base64Url encoded string.
   */
  base64UrlDecode(str) {
    let base64 = str.replace(/-/g, "+").replace(/_/g, "/");
    switch (base64.length % 4) {
      case 0:
        break;
      case 2:
        base64 += "==";
        break;
      case 3:
        base64 += "=";
        break;
      default:
        throw new Error("Invalid base64 string");
    }
    return Buffer.from(base64, "base64").toString();
  }
};

// ../mikroauth/src/MagicLinkEmailTemplates.ts
var MagicLinkEmailTemplates = class {
  templates;
  constructor(templateConfig) {
    if (templateConfig) {
      this.templates = templateConfig;
    } else this.templates = templateDefaults;
  }
  /**
   * @description Create the text content for a magic link email.
   */
  getText(magicLink, expiryMinutes, metadata) {
    return this.templates.textVersion(magicLink, expiryMinutes, metadata).trim();
  }
  /**
   * @description Create the HTML content for a magic link email.
   */
  getHtml(magicLink, expiryMinutes, metadata) {
    return this.templates.htmlVersion(magicLink, expiryMinutes, metadata).trim();
  }
};
var templateDefaults = {
  textVersion: (magicLink, expiryMinutes, _metadata) => `
Click this link to login: ${magicLink}

Security Information:
- Expires in ${expiryMinutes} minutes
- Can only be used once
- Should only be used by you

If you didn't request this link, please ignore this email.
`,
  htmlVersion: (magicLink, expiryMinutes, _metadata) => `
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Your Login Link</title>
  <style>
    body {
      font-family: Arial, sans-serif;
      line-height: 1.6;
      color: #333;
      max-width: 600px;
      margin: 0 auto;
      padding: 20px;
    }
    .container {
      border: 1px solid #e1e1e1;
      border-radius: 5px;
      padding: 20px;
    }
    .button {
      display: inline-block;
      background-color: #4CAF50;
      color: white;
      text-decoration: none;
      padding: 10px 20px;
      border-radius: 5px;
      margin: 20px 0;
    }
    .security-info {
      background-color: #f8f8f8;
      padding: 15px;
      border-radius: 5px;
      margin-top: 20px;
    }
    .footer {
      margin-top: 20px;
      font-size: 12px;
      color: #888;
    }
  </style>
</head>
<body>
  <div class="container">
    <h2>Your Secure Login Link</h2>
    <p>Click the button below to log in to your account:</p>
    <a href="${magicLink}" class="button">Login to Your Account</a>

    <p>
      Hello, this is a test email! Hall\xE5, MikroMail has international support for, among others, espa\xF1ol, fran\xE7ais, portugu\xEAs, \u4E2D\u6587, \u65E5\u672C\u8A9E, and \u0420\u0443\u0441\u0441\u043A\u0438\u0439!
    </p>

    <div class="security-info">
      <h3>Security Information:</h3>
      <ul>
        <li>This link expires in ${expiryMinutes} minutes</li>
        <li>Can only be used once</li>
        <li>Should only be used by you</li>
      </ul>
    </div>

    <p>If you didn't request this link, please ignore this email.</p>

    <div class="footer">
      <p>This is an automated message, please do not reply to this email.</p>
    </div>
  </div>
</body>
</html>
`
};

// ../mikroauth/src/providers/InMemoryEmailProvider.ts
var InMemoryEmailProvider = class {
  constructor(options) {
    this.options = options;
  }
  sentEmails = [];
  /**
   * @description Send an email with the in-memory provider.
   */
  async sendMail(message) {
    this.sentEmails.push(message);
    if (this.options?.logToConsole) {
      console.log("Email sent:");
      console.log(`From: ${message.from}`);
      console.log(`To: ${message.to}`);
      console.log(`Subject: ${message.subject}`);
      console.log(`Text: ${message.text}`);
    }
    if (this.options?.onSend) this.options.onSend(message);
  }
  /**
   * @description Get all sent emails (for testing purposes).
   */
  getSentEmails() {
    return [...this.sentEmails];
  }
  /**
   * @description Clear sent emails history (for testing purposes).
   */
  clearSentEmails() {
    this.sentEmails = [];
  }
};

// ../mikroauth/src/providers/InMemoryStorageProvider.ts
import { EventEmitter } from "node:events";
var InMemoryStorageProvider = class {
  data = /* @__PURE__ */ new Map();
  collections = /* @__PURE__ */ new Map();
  expiryEmitter = new EventEmitter();
  expiryCheckInterval;
  constructor(checkIntervalMs = 1e3) {
    this.expiryCheckInterval = setInterval(
      () => this.checkExpiredItems(),
      checkIntervalMs
    );
  }
  /**
   * @description Clean up resources.
   */
  destroy() {
    clearInterval(this.expiryCheckInterval);
    this.data.clear();
    this.collections.clear();
    this.expiryEmitter.removeAllListeners();
  }
  /**
   * @description Check for and remove expired items.
   */
  checkExpiredItems() {
    const now = Date.now();
    for (const [key, item] of this.data.entries()) {
      if (item.expiry && item.expiry < now) {
        this.data.delete(key);
        this.expiryEmitter.emit("expired", key);
      }
    }
    for (const [key, collection] of this.collections.entries()) {
      if (collection.expiry && collection.expiry < now) {
        this.collections.delete(key);
        this.expiryEmitter.emit("expired", key);
      }
    }
  }
  /**
   * @description Set a value with optional expiry.
   */
  async set(key, value, expirySeconds) {
    const expiry = expirySeconds ? Date.now() + expirySeconds * 1e3 : null;
    this.data.set(key, { value, expiry });
  }
  /**
   * @description Get a value by key.
   */
  async get(key) {
    const item = this.data.get(key);
    if (!item) return null;
    if (item.expiry && item.expiry < Date.now()) {
      this.data.delete(key);
      return null;
    }
    return item.value;
  }
  /**
   * @description Delete a key.
   */
  async delete(key) {
    this.data.delete(key);
    this.collections.delete(key);
  }
  /**
   * @description Add an item to a collection.
   */
  async addToCollection(collectionKey, item, expirySeconds) {
    if (!this.collections.has(collectionKey)) {
      this.collections.set(collectionKey, {
        items: [],
        expiry: expirySeconds ? Date.now() + expirySeconds * 1e3 : null
      });
    }
    const collection = this.collections.get(collectionKey);
    if (!collection) return;
    if (expirySeconds) collection.expiry = Date.now() + expirySeconds * 1e3;
    collection.items.push(item);
  }
  /**
   * @description Remove an item from a collection.
   */
  async removeFromCollection(collectionKey, item) {
    const collection = this.collections.get(collectionKey);
    if (!collection) return;
    collection.items = collection.items.filter((i) => i !== item);
  }
  /**
   * @description Get all items in a collection.
   */
  async getCollection(collectionKey) {
    const collection = this.collections.get(collectionKey);
    return collection ? [...collection.items] : [];
  }
  /**
   * @description Get the number of items in a collection.
   */
  async getCollectionSize(collectionKey) {
    const collection = this.collections.get(collectionKey);
    return collection ? collection.items.length : 0;
  }
  /**
   * @description Remove and return the oldest item from a collection.
   */
  async removeOldestFromCollection(collectionKey) {
    const collection = this.collections.get(collectionKey);
    if (!collection || collection.items.length === 0) return null;
    return collection.items.shift() || null;
  }
  /**
   * @description Find keys matching a pattern (simple wildcard support).
   */
  async findKeys(pattern) {
    const regexPattern = pattern.replace(/\*/g, ".*").replace(/\?/g, ".");
    const regex = new RegExp(`^${regexPattern}$`);
    const dataKeys = Array.from(this.data.keys()).filter(
      (key) => regex.test(key)
    );
    const collectionKeys = Array.from(this.collections.keys()).filter(
      (key) => regex.test(key)
    );
    return [.../* @__PURE__ */ new Set([...dataKeys, ...collectionKeys])];
  }
};

// ../mikroauth/src/utils/isValidEmail.ts
function isValidEmail(email) {
  if (!email || email.trim() === "") return false;
  const atSymbolCount = (email.match(/@/g) || []).length;
  if (atSymbolCount !== 1) return false;
  const [localPart, domain] = email.split("@");
  if (!localPart || !domain) return false;
  if (email.includes("..")) return false;
  if (!isValidLocalPart(localPart)) return false;
  if (!isValidDomain(domain)) return false;
  return true;
}
function isValidLocalPart(localPart) {
  if (localPart.startsWith('"') && localPart.endsWith('"')) {
    const quotedContent = localPart.slice(1, -1);
    return !quotedContent.includes('"');
  }
  if (localPart.length > 64) return false;
  if (localPart.startsWith(".") || localPart.endsWith(".")) return false;
  const validLocalPartRegex = /^[a-zA-Z0-9!#$%&'*+/=?^_`{|}~.-]+$/;
  return validLocalPartRegex.test(localPart);
}
function isValidDomain(domain) {
  if (domain.startsWith("[") && domain.endsWith("]")) {
    const ipContent = domain.slice(1, -1);
    if (ipContent.startsWith("IPv6:")) return isValidIPv6(ipContent.slice(5));
    return isValidIPv4(ipContent);
  }
  const domainParts = domain.split(".");
  if (domainParts.length === 0) return false;
  for (const part of domainParts) {
    if (!part || part.length > 63) return false;
    const validDomainPartRegex = /^[a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$/;
    if (!validDomainPartRegex.test(part)) return false;
  }
  if (domainParts.length > 1) {
    const tld = domainParts[domainParts.length - 1];
    const validTldRegex = /^[a-zA-Z]{2,}$/;
    if (!validTldRegex.test(tld)) return false;
  }
  return true;
}
function isValidIPv4(ip) {
  const ipv4Regex = /^(25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)(\.(25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)){3}$/;
  return ipv4Regex.test(ip);
}
function isValidIPv6(ip) {
  const ipv6Regex = /^[a-fA-F0-9:]+$/;
  if (!ipv6Regex.test(ip)) return false;
  const parts = ip.split(":");
  if (parts.length < 2 || parts.length > 8) return false;
  return true;
}

// ../mikroauth/src/config/mikroauthOptions.ts
var defaults = configDefaults();
var mikroauthOptions = (customConfig) => {
  const configuration = {
    configFilePath: "mikroauth.config.json",
    args: process.argv,
    options: [
      // Auth configuration
      {
        flag: "--jwtSecret",
        path: "auth.jwtSecret",
        defaultValue: defaults.auth.jwtSecret
      },
      {
        flag: "--magicLinkExpirySeconds",
        path: "auth.magicLinkExpirySeconds",
        defaultValue: defaults.auth.magicLinkExpirySeconds
      },
      {
        flag: "--jwtExpirySeconds",
        path: "auth.jwtExpirySeconds",
        defaultValue: defaults.auth.jwtExpirySeconds
      },
      {
        flag: "--refreshTokenExpirySeconds",
        path: "auth.refreshTokenExpirySeconds",
        defaultValue: defaults.auth.refreshTokenExpirySeconds
      },
      {
        flag: "--maxActiveSessions",
        path: "auth.maxActiveSessions",
        defaultValue: defaults.auth.maxActiveSessions
      },
      {
        flag: "--appUrl",
        path: "auth.appUrl",
        defaultValue: defaults.auth.appUrl
      },
      {
        flag: "--debug",
        path: "auth.debug",
        isFlag: true,
        defaultValue: defaults.auth.debug
      },
      // Email configuration
      {
        flag: "--emailSubject",
        path: "email.emailSubject",
        defaultValue: "Your Secure Login Link"
      },
      {
        flag: "--emailHost",
        path: "email.host",
        defaultValue: defaults.email.host
      },
      {
        flag: "--emailUser",
        path: "email.user",
        defaultValue: defaults.email.user
      },
      {
        flag: "--emailPassword",
        path: "email.password",
        defaultValue: defaults.email.password
      },
      {
        flag: "--emailPort",
        path: "email.port",
        defaultValue: defaults.email.port
      },
      {
        flag: "--emailSecure",
        path: "email.secure",
        isFlag: true,
        defaultValue: defaults.email.secure
      },
      {
        flag: "--emailMaxRetries",
        path: "email.maxRetries",
        defaultValue: defaults.email.maxRetries
      },
      {
        flag: "--debug",
        path: "email.debug",
        isFlag: true,
        defaultValue: defaults.email.debug
      },
      // Storage configuration
      {
        flag: "--dir",
        path: "storage.databaseDirectory",
        defaultValue: defaults.storage.databaseDirectory
      },
      {
        flag: "--encryptionKey",
        path: "storage.encryptionKey",
        defaultValue: defaults.storage.encryptionKey
      },
      {
        flag: "--debug",
        path: "storage.debug",
        defaultValue: defaults.storage.debug
      },
      // Server configuration
      {
        flag: "--port",
        path: "server.port",
        defaultValue: defaults.server.port
      },
      {
        flag: "--host",
        path: "server.host",
        defaultValue: defaults.server.host
      },
      {
        flag: "--https",
        path: "server.useHttps",
        isFlag: true,
        defaultValue: defaults.server.useHttps
      },
      {
        flag: "--https",
        path: "server.useHttp2",
        isFlag: true,
        defaultValue: defaults.server.useHttp2
      },
      {
        flag: "--cert",
        path: "server.sslCert",
        defaultValue: defaults.server.sslCert
      },
      {
        flag: "--key",
        path: "server.sslKey",
        defaultValue: defaults.server.sslKey
      },
      {
        flag: "--ca",
        path: "server.sslCa",
        defaultValue: defaults.server.sslCa
      },
      {
        flag: "--ratelimit",
        path: "server.rateLimit.enabled",
        defaultValue: defaults.server.rateLimit.enabled,
        isFlag: true
      },
      {
        flag: "--rps",
        path: "server.rateLimit.requestsPerMinute",
        defaultValue: defaults.server.rateLimit.requestsPerMinute
      },
      {
        flag: "--allowed",
        path: "server.allowedDomains",
        defaultValue: defaults.server.allowedDomains,
        parser: parsers.array
      },
      {
        flag: "--debug",
        path: "server.debug",
        isFlag: true,
        defaultValue: defaults.server.debug
      }
    ]
  };
  if (customConfig) configuration.config = customConfig;
  return configuration;
};

// ../mikroauth/src/MikroAuth.ts
var messages = {
  linkSent: "If a matching account was found, a magic link has been sent.",
  revokedSuccess: "All other sessions revoked successfully.",
  logoutSuccess: "Logged out successfully."
};
var MikroAuth = class {
  config;
  email;
  storage;
  jwtService;
  templates;
  constructor(options, emailProvider, storageProvider) {
    const config = new MikroConf(
      mikroauthOptions({ auth: options.auth, email: options.email })
    ).get();
    if (config.auth.debug) console.log("Using configuration:", config);
    this.config = config;
    this.email = emailProvider || new InMemoryEmailProvider();
    this.storage = storageProvider || new InMemoryStorageProvider();
    this.jwtService = new JsonWebToken(config.auth.jwtSecret);
    this.templates = new MagicLinkEmailTemplates(config?.auth.templates);
    this.checkIfUsingDefaultCredentialsInProduction();
  }
  /**
   * @description Verify that we are not using defaults.
   */
  checkIfUsingDefaultCredentialsInProduction() {
    if (process.env.NODE_ENV === "production" && this.config.auth.jwtSecret === configDefaults().auth.jwtSecret) {
      console.error(
        "WARNING: Using default secrets in production environment!"
      );
      process.exit(1);
    }
  }
  /**
   * @description Generates a secure token.
   */
  generateToken(email) {
    const timestamp = Date.now().toString();
    const random = crypto2.randomBytes(32).toString("hex");
    return crypto2.createHash("sha256").update(`${email}:${timestamp}:${random}`).digest("hex");
  }
  /**
   * @description Generate a JWT for an authenticated user.
   */
  generateJsonWebToken(user) {
    return this.jwtService.sign({
      sub: user.id,
      email: user.email,
      username: user.username,
      role: user.role,
      exp: Math.floor(Date.now() / 1e3) + 60 * 60 * 24
    });
  }
  /**
   * @description Generates a refresh token.
   */
  generateRefreshToken() {
    return crypto2.randomBytes(40).toString("hex");
  }
  /**
   * @description Tracks a user session in storage.
   */
  async trackSession(email, refreshToken, metadata) {
    const sessionKey = `sessions:${email}`;
    const size = await this.storage.getCollectionSize(sessionKey);
    if (size >= this.config.auth.maxActiveSessions) {
      const oldestToken = await this.storage.removeOldestFromCollection(sessionKey);
      if (oldestToken) await this.storage.delete(`refresh:${oldestToken}`);
    }
    await this.storage.addToCollection(
      sessionKey,
      refreshToken,
      this.config.auth.refreshTokenExpirySeconds
    );
    await this.storage.set(
      `refresh:${refreshToken}`,
      JSON.stringify(metadata),
      this.config.auth.refreshTokenExpirySeconds
    );
  }
  /**
   * @description Creates the actual magic link URL, using the token and email.
   */
  generateMagicLinkUrl(params) {
    const { token, email, appUrl } = params;
    const baseUrl = appUrl || this.config.auth.appUrl;
    try {
      new URL(baseUrl);
      return `${baseUrl}?token=${encodeURIComponent(token)}&email=${encodeURIComponent(email)}`;
    } catch (_error) {
      throw new Error("Invalid base URL configuration");
    }
  }
  /**
   * @description Creates and sends a magic link to the user.
   */
  async createMagicLink(params) {
    const { email, ip, metadata, appUrl, subject } = params;
    if (!isValidEmail(email)) throw new Error("Valid email required");
    try {
      const token = this.generateToken(email);
      const userKey = `magic_link:${token}`;
      const storageMetadata = {
        email,
        ipAddress: ip || "unknown",
        createdAt: Date.now()
      };
      await this.storage.set(
        userKey,
        JSON.stringify(storageMetadata),
        this.config.auth.magicLinkExpirySeconds
      );
      const existingTokens = await this.storage.findKeys("magic_link:*");
      for (const key of existingTokens) {
        if (key === userKey) continue;
        const data = await this.storage.get(key);
        if (data) {
          try {
            const parsed = JSON.parse(data);
            if (parsed.email === email) await this.storage.delete(key);
          } catch (_error) {
          }
        }
      }
      const magicLink = this.generateMagicLinkUrl({ token, email, appUrl });
      const expiryMinutes = Math.ceil(
        this.config.auth.magicLinkExpirySeconds / 60
      );
      await this.email.sendMail({
        from: this.config.email.user,
        to: email,
        subject: subject || this.config.email.emailSubject,
        text: this.templates.getText(magicLink, expiryMinutes, metadata),
        html: this.templates.getHtml(magicLink, expiryMinutes, metadata)
      });
      return { message: messages.linkSent };
    } catch (error) {
      console.error(`Failed to process magic link request: ${error}`);
      throw new Error("Failed to process magic link request");
    }
  }
  /**
   * @description Creates credentials/tokens directly without sending an email.
   * This method is useful for programmatic use cases such as SSO integrations,
   * where you need to authenticate a user and obtain tokens directly without
   * going through the magic link flow.
   */
  async createToken(params) {
    const { email, username, role, ip } = params;
    if (!isValidEmail(email)) throw new Error("Valid email required");
    try {
      const tokenId = crypto2.randomBytes(16).toString("hex");
      const refreshToken = this.generateRefreshToken();
      const createdAt = Date.now();
      const payload = {
        sub: email,
        username,
        role,
        jti: tokenId,
        lastLogin: createdAt,
        metadata: {
          ip: ip || "unknown"
        },
        exp: Math.floor(Date.now() / 1e3) + 60 * 60 * 24
        // 24 hours
      };
      const accessToken = this.jwtService.sign(payload, {
        exp: this.config.auth.jwtExpirySeconds
      });
      const metadata = {
        email,
        username,
        role,
        ipAddress: ip || "unknown",
        tokenId,
        createdAt,
        lastLogin: createdAt
      };
      await this.trackSession(email, refreshToken, metadata);
      return {
        accessToken,
        refreshToken,
        exp: this.config.auth.jwtExpirySeconds,
        tokenType: "Bearer"
      };
    } catch (error) {
      console.error("Token creation error:", error);
      throw new Error("Token creation failed");
    }
  }
  /**
   * @description Verifies a magic link token and creates session tokens.
   */
  async verifyToken(params) {
    const { token, email } = params;
    try {
      const userKey = `magic_link:${token}`;
      const storedData = await this.storage.get(userKey);
      if (!storedData) throw new Error("Invalid or expired token");
      const metadata = JSON.parse(storedData);
      if (metadata.email !== email) throw new Error("Email mismatch");
      const username = metadata.username;
      const role = metadata.role;
      await this.storage.delete(userKey);
      const tokenId = crypto2.randomBytes(16).toString("hex");
      const refreshToken = this.generateRefreshToken();
      const payload = {
        sub: email,
        username,
        role,
        jti: tokenId,
        lastLogin: metadata.createdAt,
        metadata: {
          ip: metadata.ipAddress
        },
        exp: Math.floor(Date.now() / 1e3) + 60 * 60 * 24
        // 24 hours
      };
      const accessToken = this.jwtService.sign(payload, {
        exp: this.config.auth.jwtExpirySeconds
      });
      await this.trackSession(email, refreshToken, {
        ...metadata,
        tokenId,
        createdAt: Date.now()
      });
      const result = {
        accessToken,
        refreshToken,
        exp: this.config.auth.jwtExpirySeconds,
        tokenType: "Bearer"
      };
      return result;
    } catch (error) {
      console.error("Token verification error:", error);
      throw new Error("Verification failed");
    }
  }
  /**
   * @description Refreshes an access token using a refresh token.
   */
  async refreshAccessToken(refreshToken) {
    try {
      const refreshData = await this.storage.get(`refresh:${refreshToken}`);
      if (!refreshData) throw new Error("Invalid or expired refresh token");
      const metadata = JSON.parse(refreshData);
      const email = metadata.email;
      if (!email) throw new Error("Invalid refresh token data");
      const username = metadata.username;
      const role = metadata.role;
      const tokenId = crypto2.randomBytes(16).toString("hex");
      const payload = {
        sub: email,
        username,
        role,
        jti: tokenId,
        lastLogin: metadata.lastLogin || metadata.createdAt,
        metadata: {
          ip: metadata.ipAddress
        }
      };
      const accessToken = this.jwtService.sign(payload, {
        exp: this.config.auth.jwtExpirySeconds
      });
      metadata.lastUsed = Date.now();
      await this.storage.set(
        `refresh:${refreshToken}`,
        JSON.stringify(metadata),
        this.config.auth.refreshTokenExpirySeconds
      );
      return {
        accessToken,
        refreshToken,
        exp: this.config.auth.jwtExpirySeconds,
        tokenType: "Bearer"
      };
    } catch (error) {
      console.error("Token refresh error:", error);
      throw new Error("Token refresh failed");
    }
  }
  /**
   * @description Verifies a JWT token.
   */
  verify(token) {
    try {
      const payload = this.jwtService.verify(token);
      return payload;
    } catch (_error) {
      throw new Error("Invalid token");
    }
  }
  /**
   * @description Logs out a user by revoking their session token.
   */
  async logout(refreshToken) {
    try {
      if (!refreshToken || typeof refreshToken !== "string")
        throw new Error("Refresh token is required");
      const refreshData = await this.storage.get(`refresh:${refreshToken}`);
      if (!refreshData) return { message: messages.logoutSuccess };
      const metadata = JSON.parse(refreshData);
      const email = metadata.email;
      if (!email) throw new Error("Invalid refresh token data");
      await this.storage.delete(`refresh:${refreshToken}`);
      const sessionKey = `sessions:${email}`;
      await this.storage.removeFromCollection(sessionKey, refreshToken);
      return { message: messages.logoutSuccess };
    } catch (error) {
      console.error("Logout error:", error);
      throw new Error("Logout failed");
    }
  }
  /**
   * @description Gets all active sessions for a user.
   */
  async getSessions(request) {
    try {
      if (!request.user?.email) throw new Error("User not authenticated");
      const email = request.user.email;
      const currentRefreshToken = request.body?.refreshToken;
      const sessionKey = `sessions:${email}`;
      const refreshTokens = await this.storage.getCollection(sessionKey);
      const sessionsPromises = refreshTokens.map(async (token) => {
        try {
          const data = await this.storage.get(`refresh:${token}`);
          if (!data) {
            await this.storage.removeFromCollection(sessionKey, token);
            return null;
          }
          const metadata = JSON.parse(data);
          return {
            id: `${token.substring(0, 8)}...`,
            // Only show part of the token for security
            createdAt: metadata.createdAt || 0,
            lastLogin: metadata.lastLogin || metadata.createdAt || 0,
            lastUsed: metadata.lastUsed || metadata.createdAt || 0,
            metadata: {
              ip: metadata.ipAddress
            },
            isCurrentSession: token === currentRefreshToken
          };
        } catch (_error) {
          await this.storage.removeFromCollection(sessionKey, token);
          return null;
        }
      });
      const sessions = (await Promise.all(sessionsPromises)).filter(
        Boolean
      );
      sessions.sort((a, b) => b.createdAt - a.createdAt);
      return { sessions };
    } catch (error) {
      console.error("Get sessions error:", error);
      throw new Error("Failed to fetch sessions");
    }
  }
  /**
   * @description Revokes all active sessions for a user.
   */
  async revokeSessions(request) {
    try {
      if (!request.user?.email) throw new Error("User not authenticated");
      const email = request.user.email;
      const currentRefreshToken = request.body?.refreshToken;
      const sessionKey = `sessions:${email}`;
      const refreshTokens = await this.storage.getCollection(sessionKey);
      for (const token of refreshTokens) {
        if (currentRefreshToken && token === currentRefreshToken) continue;
        await this.storage.delete(`refresh:${token}`);
      }
      await this.storage.delete(sessionKey);
      if (currentRefreshToken) {
        const refreshData = await this.storage.get(
          `refresh:${currentRefreshToken}`
        );
        if (refreshData) {
          await this.storage.addToCollection(
            sessionKey,
            currentRefreshToken,
            this.config.auth.refreshTokenExpirySeconds
          );
        }
      }
      return { message: messages.revokedSuccess };
    } catch (error) {
      console.error("Revoke sessions error:", error);
      throw new Error("Failed to revoke sessions");
    }
  }
  /**
   * @description Middleware to authenticate requests with JWT tokens.
   */
  authenticate(request, next) {
    try {
      const authHeader = request.headers?.authorization;
      if (!authHeader || !authHeader.startsWith("Bearer "))
        throw new Error("Authentication required");
      const token = authHeader.split(" ")[1];
      try {
        const payload = this.verify(token);
        request.user = { email: payload.sub };
        next();
      } catch (_error) {
        throw new Error("Invalid or expired token");
      }
    } catch (error) {
      next(error);
    }
  }
};

// ../mikroauth/src/utils/encryption.ts
import {
  createCipheriv,
  createDecipheriv,
  randomBytes,
  scryptSync
} from "node:crypto";
var Encryption = class {
  key;
  algorithm = "aes-256-gcm";
  keyLength = 32;
  // 256 bits
  constructor(password) {
    this.key = scryptSync(password, "mikroauth-salt", this.keyLength);
  }
  /**
   * @description Encrypt a string value.
   * @param plaintext - The text to encrypt
   * @returns Encrypted data in format: iv:authTag:ciphertext (all hex-encoded)
   */
  encrypt(plaintext) {
    const iv = randomBytes(12);
    const cipher = createCipheriv(this.algorithm, this.key, iv);
    const encrypted = Buffer.concat([
      cipher.update(plaintext, "utf8"),
      cipher.final()
    ]);
    const authTag = cipher.getAuthTag();
    return `${iv.toString("hex")}:${authTag.toString("hex")}:${encrypted.toString("hex")}`;
  }
  /**
   * @description Decrypt an encrypted string.
   * @param ciphertext - The encrypted data in format: iv:authTag:ciphertext
   * @returns Decrypted plaintext
   * @throws Error if decryption fails (invalid key, corrupted data, etc.)
   */
  decrypt(ciphertext) {
    const parts = ciphertext.split(":");
    if (parts.length !== 3) {
      throw new Error("Invalid encrypted data format");
    }
    const [ivHex, authTagHex, encryptedHex] = parts;
    const iv = Buffer.from(ivHex, "hex");
    const authTag = Buffer.from(authTagHex, "hex");
    const encrypted = Buffer.from(encryptedHex, "hex");
    const decipher = createDecipheriv(this.algorithm, this.key, iv);
    decipher.setAuthTag(authTag);
    const decrypted = Buffer.concat([
      decipher.update(encrypted),
      decipher.final()
    ]);
    return decrypted.toString("utf8");
  }
};

// ../mikroauth/src/providers/PikoDBProvider.ts
var PikoDBProvider = class {
  db;
  encryption;
  PREFIX_KV = "kv:";
  PREFIX_COLLECTION = "coll:";
  TABLE_NAME = "mikroauth";
  constructor(pikoDB, encryptionKey) {
    this.db = pikoDB;
    if (encryptionKey) {
      this.encryption = new Encryption(encryptionKey);
    }
  }
  /**
   * @description Start the PikoDB instance.
   */
  async start() {
    await this.db.start();
  }
  /**
   * @description Close the database connection and clean up resources.
   */
  async close() {
    await this.db.close();
  }
  /**
   * @description Set a value with optional expiry.
   */
  async set(key, value, expirySeconds) {
    const dbKey = `${this.PREFIX_KV}${key}`;
    const storedValue = this.encryption ? this.encryption.encrypt(value) : value;
    const expiration = expirySeconds ? Date.now() + expirySeconds * 1e3 : void 0;
    await this.db.write(this.TABLE_NAME, dbKey, storedValue, expiration);
  }
  /**
   * @description Get a value by key.
   */
  async get(key) {
    const dbKey = `${this.PREFIX_KV}${key}`;
    const result = await this.db.get(this.TABLE_NAME, dbKey);
    if (!result) return null;
    return this.encryption ? this.encryption.decrypt(result) : result;
  }
  /**
   * @description Delete a key.
   */
  async delete(key) {
    const dbKey = `${this.PREFIX_KV}${key}`;
    await this.db.delete(this.TABLE_NAME, dbKey);
  }
  /**
   * @description Add an item to a collection.
   */
  async addToCollection(collectionKey, item, expirySeconds) {
    const dbKey = `${this.PREFIX_COLLECTION}${collectionKey}`;
    const existingCollection = await this.db.get(this.TABLE_NAME, dbKey);
    let collection = [];
    if (existingCollection) {
      const decrypted = this.encryption ? this.encryption.decrypt(existingCollection) : existingCollection;
      collection = JSON.parse(decrypted);
    }
    if (!collection.includes(item)) collection.push(item);
    const serialized = JSON.stringify(collection);
    const storedValue = this.encryption ? this.encryption.encrypt(serialized) : serialized;
    const expiration = expirySeconds ? Date.now() + expirySeconds * 1e3 : void 0;
    await this.db.write(this.TABLE_NAME, dbKey, storedValue, expiration);
  }
  /**
   * @description Remove an item from a collection.
   */
  async removeFromCollection(collectionKey, item) {
    const dbKey = `${this.PREFIX_COLLECTION}${collectionKey}`;
    const existingCollection = await this.db.get(this.TABLE_NAME, dbKey);
    if (!existingCollection) return;
    const decrypted = this.encryption ? this.encryption.decrypt(existingCollection) : existingCollection;
    let collection = JSON.parse(decrypted);
    collection = collection.filter((i) => i !== item);
    const serialized = JSON.stringify(collection);
    const storedValue = this.encryption ? this.encryption.encrypt(serialized) : serialized;
    await this.db.write(this.TABLE_NAME, dbKey, storedValue);
  }
  /**
   * @description Get all items in a collection.
   */
  async getCollection(collectionKey) {
    const dbKey = `${this.PREFIX_COLLECTION}${collectionKey}`;
    const result = await this.db.get(this.TABLE_NAME, dbKey);
    if (!result) return [];
    const decrypted = this.encryption ? this.encryption.decrypt(result) : result;
    const collection = JSON.parse(decrypted);
    return collection;
  }
  /**
   * @description Get the number of items in a collection.
   */
  async getCollectionSize(collectionKey) {
    const items = await this.getCollection(collectionKey);
    return items.length;
  }
  /**
   * @description Remove and return the oldest item from a collection.
   */
  async removeOldestFromCollection(collectionKey) {
    const dbKey = `${this.PREFIX_COLLECTION}${collectionKey}`;
    const existingCollection = await this.db.get(this.TABLE_NAME, dbKey);
    if (!existingCollection) return null;
    const decrypted = this.encryption ? this.encryption.decrypt(existingCollection) : existingCollection;
    const collection = JSON.parse(decrypted);
    if (collection.length === 0) return null;
    const oldest = collection.shift();
    const serialized = JSON.stringify(collection);
    const storedValue = this.encryption ? this.encryption.encrypt(serialized) : serialized;
    await this.db.write(this.TABLE_NAME, dbKey, storedValue);
    return oldest;
  }
  /**
   * @description Find keys matching a pattern.
   * Supports wildcards: * (any characters) and ? (single character).
   */
  async findKeys(pattern) {
    const regexPattern = pattern.replace(/\./g, "\\.").replace(/\*/g, ".*").replace(/\?/g, ".");
    const regex = new RegExp(`^${regexPattern}$`);
    const results = await this.db.get(this.TABLE_NAME);
    if (!Array.isArray(results)) return [];
    return results.filter((entry) => {
      const key = entry[0];
      return typeof key === "string" && key.startsWith(this.PREFIX_KV);
    }).map((entry) => entry[0].substring(this.PREFIX_KV.length)).filter((key) => regex.test(key));
  }
};

// ../../../../../private/tmp/mikromail.mjs
import { existsSync as existsSync2, readFileSync as readFileSync2 } from "node:fs";
import { Buffer as Buffer2 } from "node:buffer";
import crypto3 from "node:crypto";
import net from "node:net";
import os from "node:os";
import tls from "node:tls";
import { promises as dnsPromises } from "node:dns";
var ValidationError2 = class extends Error {
  constructor(message) {
    super();
    this.name = "ValidationError";
    this.message = message;
    this.cause = { statusCode: 400 };
  }
};
var Configuration = class {
  config;
  defaults = {
    configFilePath: "mikromail.config.json",
    args: []
  };
  /**
   * @description Creates a new Configuration instance.
   */
  constructor(options) {
    const configuration = options?.config || {};
    const configFilePath = options?.configFilePath || this.defaults.configFilePath;
    const args = options?.args || this.defaults.args;
    this.config = this.create(configFilePath, args, configuration);
  }
  /**
   * @description Creates a configuration object by merging defaults, config file settings,
   * and CLI arguments (in order of increasing precedence)
   * @param configFilePath Path to the configuration file.
   * @param args Command line arguments array.
   * @param configuration User-provided configuration input.
   * @returns The merged configuration object.
   */
  create(configFilePath, args, configuration) {
    const defaults2 = {
      host: "",
      user: "",
      password: "",
      port: 465,
      secure: true,
      debug: false,
      maxRetries: 2,
      skipEmailValidation: false,
      skipMXRecordCheck: false
    };
    let fileConfig = {};
    if (existsSync2(configFilePath)) {
      try {
        const fileContent = readFileSync2(configFilePath, "utf8");
        fileConfig = JSON.parse(fileContent);
        console.log(`Loaded configuration from ${configFilePath}`);
      } catch (error) {
        console.error(
          `Error reading config file: ${error instanceof Error ? error.message : String(error)}`
        );
      }
    }
    const cliConfig = this.parseCliArgs(args);
    return {
      ...defaults2,
      ...configuration,
      ...fileConfig,
      ...cliConfig
    };
  }
  /**
   * @description Parses command line arguments into a configuration object.
   * @param args Command line arguments array.
   * @returns Parsed CLI configuration.
   */
  parseCliArgs(args) {
    const cliConfig = {};
    for (let i = 2; i < args.length; i++) {
      const arg = args[i];
      switch (arg) {
        case "--host":
          if (i + 1 < args.length) cliConfig.host = args[++i];
          break;
        case "--user":
          if (i + 1 < args.length) cliConfig.user = args[++i];
          break;
        case "--password":
          if (i + 1 < args.length) cliConfig.password = args[++i];
          break;
        case "--port":
          if (i + 1 < args.length) {
            const value = Number.parseInt(args[++i], 10);
            if (!Number.isNaN(value)) cliConfig.port = value;
          }
          break;
        case "--secure":
          cliConfig.secure = true;
          break;
        case "--debug":
          cliConfig.debug = true;
          break;
        case "--retries":
          if (i + 1 < args.length) {
            const value = Number.parseInt(args[++i], 10);
            if (!Number.isNaN(value)) cliConfig.maxRetries = value;
          }
          break;
      }
    }
    return cliConfig;
  }
  /**
   * @description Validates the configuration.
   * @throws Error if the configuration is invalid.
   */
  validate() {
    if (!this.config.host) throw new ValidationError2("Host value not found");
  }
  /**
   * @description Returns the complete configuration.
   * @returns The configuration object.
   */
  get() {
    this.validate();
    return this.config;
  }
};
function validateEmail(email) {
  try {
    const [localPart, domain] = email.split("@");
    if (!localPart || localPart.length > 64) return false;
    if (localPart.startsWith(".") || localPart.endsWith(".") || localPart.includes(".."))
      return false;
    if (!/^[a-zA-Z0-9!#$%&'*+\-/=?^_`{|}~.]+$/.test(localPart)) return false;
    if (!domain || domain.length > 255) return false;
    if (domain.startsWith("[") && domain.endsWith("]")) {
      const ipContent = domain.slice(1, -1);
      if (ipContent.startsWith("IPv6:")) return true;
      const ipv4Regex = /^[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}$/;
      return ipv4Regex.test(ipContent);
    }
    if (domain.startsWith(".") || domain.endsWith(".") || domain.includes(".."))
      return false;
    const domainParts = domain.split(".");
    if (domainParts.length < 2 || domainParts[domainParts.length - 1].length < 2)
      return false;
    for (const part of domainParts) {
      if (!part || part.length > 63) return false;
      if (!/^[a-zA-Z0-9]([a-zA-Z0-9-]*[a-zA-Z0-9])?$/.test(part)) return false;
    }
    return true;
  } catch (_error) {
    return false;
  }
}
async function verifyMXRecords(domain) {
  try {
    const records = await dnsPromises.resolveMx(domain);
    return !!records && records.length > 0;
  } catch (_error) {
    return false;
  }
}
async function verifyEmailDomain(email) {
  try {
    const domain = email.split("@")[1];
    if (!domain) return false;
    return await verifyMXRecords(domain);
  } catch (_error) {
    return false;
  }
}
var SMTPClient = class {
  config;
  socket;
  connected;
  lastCommand;
  serverCapabilities;
  secureMode;
  retryCount;
  maxEmailSize = 10485760;
  // 10MB
  constructor(config) {
    this.config = {
      host: config.host,
      user: config.user,
      password: config.password,
      port: config.port ?? (config.secure ? 465 : 587),
      secure: config.secure ?? true,
      debug: config.debug ?? false,
      timeout: config.timeout ?? 1e4,
      clientName: config.clientName ?? os.hostname(),
      maxRetries: config.maxRetries ?? 3,
      retryDelay: config.retryDelay ?? 1e3,
      skipAuthentication: config.skipAuthentication || false,
      skipEmailValidation: config.skipEmailValidation || false,
      skipMXRecordCheck: config.skipMXRecordCheck || false
    };
    this.socket = null;
    this.connected = false;
    this.lastCommand = "";
    this.serverCapabilities = [];
    this.secureMode = this.config.secure;
    this.retryCount = 0;
  }
  /**
   * Log debug messages if debug mode is enabled
   */
  log(message, isError = false) {
    if (this.config.debug) {
      const prefix = isError ? "SMTP ERROR: " : "SMTP: ";
      console.log(`${prefix}${message}`);
    }
  }
  /**
   * Connect to the SMTP server
   */
  async connect() {
    return new Promise((resolve, reject) => {
      const connectionTimeout = setTimeout(() => {
        reject(new Error(`Connection timeout after ${this.config.timeout}ms`));
        this.socket?.destroy();
      }, this.config.timeout);
      try {
        if (this.config.secure) {
          this.createTLSConnection(connectionTimeout, resolve, reject);
        } else {
          this.createPlainConnection(connectionTimeout, resolve, reject);
        }
      } catch (error) {
        clearTimeout(connectionTimeout);
        this.log(`Failed to create socket: ${error.message}`, true);
        reject(error);
      }
    });
  }
  /**
   * Create a secure TLS connection
   */
  createTLSConnection(connectionTimeout, resolve, reject) {
    this.socket = tls.connect({
      host: this.config.host,
      port: this.config.port,
      rejectUnauthorized: true,
      // Always validate TLS certificates
      minVersion: "TLSv1.2",
      // Enforce TLS 1.2 or higher
      ciphers: "HIGH:!aNULL:!MD5:!RC4"
    });
    this.setupSocketEventHandlers(connectionTimeout, resolve, reject);
  }
  /**
   * Create a plain socket connection (for later STARTTLS upgrade)
   */
  createPlainConnection(connectionTimeout, resolve, reject) {
    this.socket = net.createConnection({
      host: this.config.host,
      port: this.config.port
    });
    this.setupSocketEventHandlers(connectionTimeout, resolve, reject);
  }
  /**
   * Set up common socket event handlers
   */
  setupSocketEventHandlers(connectionTimeout, resolve, reject) {
    if (!this.socket) return;
    this.socket.once("error", (err) => {
      clearTimeout(connectionTimeout);
      this.log(`Connection error: ${err.message}`, true);
      reject(new Error(`SMTP connection error: ${err.message}`));
    });
    this.socket.once("connect", () => {
      this.log("Connected to SMTP server");
      clearTimeout(connectionTimeout);
      this.socket.once("data", (data) => {
        const greeting = data.toString().trim();
        this.log(`Server greeting: ${greeting}`);
        if (greeting.startsWith("220")) {
          this.connected = true;
          this.secureMode = this.config.secure;
          resolve();
        } else {
          reject(new Error(`Unexpected server greeting: ${greeting}`));
          this.socket.destroy();
        }
      });
    });
    this.socket.once("close", (hadError) => {
      if (this.connected) {
        this.log(`Connection closed${hadError ? " with error" : ""}`);
      } else {
        clearTimeout(connectionTimeout);
        reject(new Error("Connection closed before initialization completed"));
      }
      this.connected = false;
    });
  }
  /**
   * Upgrade connection to TLS using STARTTLS
   */
  async upgradeToTLS() {
    if (!this.socket || this.secureMode) return;
    return new Promise((resolve, reject) => {
      const plainSocket = this.socket;
      const tlsOptions = {
        socket: plainSocket,
        host: this.config.host,
        rejectUnauthorized: true,
        minVersion: "TLSv1.2",
        ciphers: "HIGH:!aNULL:!MD5:!RC4"
      };
      const tlsSocket = tls.connect(tlsOptions);
      tlsSocket.once("error", (err) => {
        this.log(`TLS upgrade error: ${err.message}`, true);
        reject(new Error(`STARTTLS error: ${err.message}`));
      });
      tlsSocket.once("secureConnect", () => {
        this.log("Connection upgraded to TLS");
        if (tlsSocket.authorized) {
          this.socket = tlsSocket;
          this.secureMode = true;
          resolve();
        } else {
          reject(
            new Error(
              `TLS certificate verification failed: ${tlsSocket.authorizationError}`
            )
          );
        }
      });
    });
  }
  /**
   * Send an SMTP command and await response
   */
  async sendCommand(command, expectedCode, timeout = this.config.timeout) {
    if (!this.socket || !this.connected) {
      throw new Error("Not connected to SMTP server");
    }
    return new Promise((resolve, reject) => {
      const commandTimeout = setTimeout(() => {
        this.socket?.removeListener("data", onData);
        reject(new Error(`Command timeout after ${timeout}ms: ${command}`));
      }, timeout);
      let responseData = "";
      const onData = (chunk) => {
        responseData += chunk.toString();
        const lines = responseData.split("\r\n");
        if (lines.length > 0 && lines[lines.length - 1] === "") {
          const lastLine = lines[lines.length - 2] || "";
          const matches = /^(\d{3})(.?)/.exec(lastLine);
          if (matches?.[1] && matches[2] !== "-") {
            this.socket?.removeListener("data", onData);
            clearTimeout(commandTimeout);
            this.log(`SMTP Response: ${responseData.trim()}`);
            if (matches[1] === expectedCode.toString()) {
              resolve(responseData.trim());
            } else {
              reject(new Error(`SMTP Error: ${responseData.trim()}`));
            }
          }
        }
      };
      this.socket.on("data", onData);
      if (command.startsWith("AUTH PLAIN") || command.startsWith("AUTH LOGIN") || this.lastCommand === "AUTH LOGIN" && !command.startsWith("AUTH")) {
        this.log("SMTP Command: [Credentials hidden]");
      } else {
        this.log(`SMTP Command: ${command}`);
      }
      this.lastCommand = command;
      this.socket.write(`${command}\r
`);
    });
  }
  /**
   * Parse EHLO response to determine server capabilities
   */
  parseCapabilities(ehloResponse) {
    const lines = ehloResponse.split("\r\n");
    this.serverCapabilities = [];
    for (let i = 1; i < lines.length; i++) {
      const line = lines[i];
      if (line.match(/^\d{3}/) && line.charAt(3) === " ") {
        const capability = line.substr(4).toUpperCase();
        this.serverCapabilities.push(capability);
      }
    }
    this.log(`Server capabilities: ${this.serverCapabilities.join(", ")}`);
  }
  /**
   * Determine the best authentication method supported by the server
   */
  getBestAuthMethod() {
    const capabilities = this.serverCapabilities.map(
      (cap) => cap.split(" ")[0]
    );
    if (capabilities.includes("AUTH")) {
      const authLine = this.serverCapabilities.find(
        (cap) => cap.startsWith("AUTH ")
      );
      if (authLine) {
        const methods = authLine.split(" ").slice(1);
        if (methods.includes("CRAM-MD5")) return "CRAM-MD5";
        if (methods.includes("LOGIN")) return "LOGIN";
        if (methods.includes("PLAIN")) return "PLAIN";
      }
    }
    return "PLAIN";
  }
  /**
   * Authenticate with the SMTP server using the best available method
   */
  async authenticate() {
    const authMethod = this.getBestAuthMethod();
    switch (authMethod) {
      case "CRAM-MD5":
        await this.authenticateCramMD5();
        break;
      case "LOGIN":
        await this.authenticateLogin();
        break;
      default:
        await this.authenticatePlain();
        break;
    }
  }
  /**
   * Authenticate using PLAIN method
   */
  async authenticatePlain() {
    const authPlain = Buffer2.from(
      `\0${this.config.user}\0${this.config.password}`
    ).toString("base64");
    await this.sendCommand(`AUTH PLAIN ${authPlain}`, 235);
  }
  /**
   * Authenticate using LOGIN method
   */
  async authenticateLogin() {
    await this.sendCommand("AUTH LOGIN", 334);
    await this.sendCommand(
      Buffer2.from(this.config.user).toString("base64"),
      334
    );
    await this.sendCommand(
      Buffer2.from(this.config.password).toString("base64"),
      235
    );
  }
  /**
   * Authenticate using CRAM-MD5 method
   */
  async authenticateCramMD5() {
    const response = await this.sendCommand("AUTH CRAM-MD5", 334);
    const challenge = Buffer2.from(response.substr(4), "base64").toString(
      "utf8"
    );
    const hmac = crypto3.createHmac("md5", this.config.password);
    hmac.update(challenge);
    const digest = hmac.digest("hex");
    const cramResponse = `${this.config.user} ${digest}`;
    const encodedResponse = Buffer2.from(cramResponse).toString("base64");
    await this.sendCommand(encodedResponse, 235);
  }
  /**
   * Generate a unique message ID
   */
  generateMessageId() {
    const random = crypto3.randomBytes(16).toString("hex");
    const domain = this.config.user.split("@")[1] || "localhost";
    return `<${random}@${domain}>`;
  }
  /**
   * Generate MIME boundary for multipart messages
   */
  generateBoundary() {
    return `----=_NextPart_${crypto3.randomBytes(12).toString("hex")}`;
  }
  /**
   * Encode string according to RFC 2047 for headers with non-ASCII characters
   */
  encodeHeaderValue(value) {
    if (/^[\x00-\x7F]*$/.test(value)) {
      return value;
    }
    return `=?UTF-8?Q?${// biome-ignore lint/suspicious/noControlCharactersInRegex: <explanation>
    value.replace(/[^\x00-\x7F]/g, (c) => {
      const hex = c.charCodeAt(0).toString(16).toUpperCase();
      return `=${hex.length < 2 ? `0${hex}` : hex}`;
    })}?=`;
  }
  /**
   * Sanitize and encode header value to prevent injection and handle internationalization
   */
  sanitizeHeader(value) {
    const sanitized = value.replace(/[\r\n\t]+/g, " ").replace(/\s{2,}/g, " ").trim();
    return this.encodeHeaderValue(sanitized);
  }
  /**
   * Create email headers with proper sanitization
   */
  createEmailHeaders(options) {
    const messageId = this.generateMessageId();
    const date = (/* @__PURE__ */ new Date()).toUTCString();
    const from = options.from || this.config.user;
    const recipients = Array.isArray(options.to) ? options.to.join(", ") : options.to;
    const headers = [
      `From: ${this.sanitizeHeader(from)}`,
      `To: ${this.sanitizeHeader(recipients)}`,
      `Subject: ${this.sanitizeHeader(options.subject)}`,
      `Message-ID: ${messageId}`,
      `Date: ${date}`,
      "MIME-Version: 1.0"
    ];
    if (options.cc) {
      const cc = Array.isArray(options.cc) ? options.cc.join(", ") : options.cc;
      headers.push(`Cc: ${this.sanitizeHeader(cc)}`);
    }
    if (options.replyTo)
      headers.push(`Reply-To: ${this.sanitizeHeader(options.replyTo)}`);
    if (options.headers) {
      for (const [name, value] of Object.entries(options.headers)) {
        if (!/^[a-zA-Z0-9-]+$/.test(name)) continue;
        if (/^(from|to|cc|bcc|subject|date|message-id)$/i.test(name)) continue;
        headers.push(`${name}: ${this.sanitizeHeader(value)}`);
      }
    }
    return headers;
  }
  /**
   * Create a multipart email with text and HTML parts
   */
  createMultipartEmail(options) {
    const { text, html } = options;
    const headers = this.createEmailHeaders(options);
    const boundary = this.generateBoundary();
    if (html && text) {
      headers.push(
        `Content-Type: multipart/alternative; boundary="${boundary}"`
      );
      return `${headers.join("\r\n")}\r
\r
--${boundary}\r
Content-Type: text/plain; charset=utf-8\r
\r
${text || ""}\r
\r
--${boundary}\r
Content-Type: text/html; charset=utf-8\r
\r
${html || ""}\r
\r
--${boundary}--\r
`;
    }
    headers.push("Content-Type: text/html; charset=utf-8");
    if (html) return `${headers.join("\r\n")}\r
\r
${html}`;
    return `${headers.join("\r\n")}\r
\r
${text || ""}`;
  }
  /**
   * Perform full SMTP handshake, including STARTTLS if needed
   */
  async smtpHandshake() {
    const ehloResponse = await this.sendCommand(
      `EHLO ${this.config.clientName}`,
      250
    );
    this.parseCapabilities(ehloResponse);
    if (!this.secureMode && this.serverCapabilities.includes("STARTTLS")) {
      await this.sendCommand("STARTTLS", 220);
      await this.upgradeToTLS();
      const secureEhloResponse = await this.sendCommand(
        `EHLO ${this.config.clientName}`,
        250
      );
      this.parseCapabilities(secureEhloResponse);
    }
    if (!this.config.skipAuthentication) {
      await this.authenticate();
    } else {
      this.log("Authentication skipped (testing mode)");
    }
  }
  /**
   * Send an email with retry capability
   */
  async sendEmail(options) {
    const from = options.from || this.config.user;
    const { to, subject } = options;
    const text = options.text || "";
    const html = options.html || "";
    if (!from || !to || !subject || !text && !html) {
      return {
        success: false,
        error: "Missing required email parameters (from, to, subject, and either text or html)"
      };
    }
    const recipients = Array.isArray(options.to) ? options.to : [options.to];
    if (!this.config.skipEmailValidation) {
      if (!validateEmail(from)) {
        return {
          success: false,
          error: "Invalid email address format"
        };
      }
      for (const recipient of recipients) {
        if (!validateEmail(recipient)) {
          return {
            success: false,
            error: `Invalid recipient email address format: ${recipient}`
          };
        }
      }
    } else {
      this.log("Email validation skipped (testing mode)");
    }
    for (this.retryCount = 0; this.retryCount <= this.config.maxRetries; this.retryCount++) {
      try {
        if (this.retryCount > 0) {
          this.log(
            `Retrying email send (attempt ${this.retryCount} of ${this.config.maxRetries})...`
          );
          await new Promise(
            (resolve) => setTimeout(resolve, this.config.retryDelay)
          );
        }
        if (!this.connected) {
          await this.connect();
          await this.smtpHandshake();
        }
        await this.sendCommand(`MAIL FROM:<${from}>`, 250);
        for (const recipient of recipients)
          await this.sendCommand(`RCPT TO:<${recipient}>`, 250);
        if (options.cc) {
          const ccList = Array.isArray(options.cc) ? options.cc : [options.cc];
          for (const cc of ccList) {
            if (validateEmail(cc))
              await this.sendCommand(`RCPT TO:<${cc}>`, 250);
          }
        }
        if (options.bcc) {
          const bccList = Array.isArray(options.bcc) ? options.bcc : [options.bcc];
          for (const bcc of bccList) {
            if (validateEmail(bcc))
              await this.sendCommand(`RCPT TO:<${bcc}>`, 250);
          }
        }
        await this.sendCommand("DATA", 354);
        const emailContent = this.createMultipartEmail(options);
        if (emailContent.length > this.maxEmailSize) {
          return {
            success: false,
            error: "Email size exceeds maximum allowed"
          };
        }
        await this.sendCommand(`${emailContent}\r
.`, 250);
        const messageIdMatch = /Message-ID: (.*)/i.exec(emailContent);
        const messageId = messageIdMatch ? messageIdMatch[1].trim() : void 0;
        return {
          success: true,
          messageId,
          message: "Email sent successfully"
        };
      } catch (error) {
        const errorMessage = error.message;
        this.log(`Error sending email: ${errorMessage}`, true);
        const isPermanentError = errorMessage.includes("5.") || // 5xx SMTP errors are permanent
        errorMessage.includes("Authentication failed") || errorMessage.includes("certificate");
        if (isPermanentError || this.retryCount >= this.config.maxRetries) {
          return {
            success: false,
            error: errorMessage
          };
        }
        try {
          if (this.connected) {
            await this.sendCommand("RSET", 250);
          }
        } catch (_error) {
        }
        this.socket?.end();
        this.connected = false;
      }
    }
    return {
      success: false,
      error: "Maximum retry count exceeded"
    };
  }
  /**
   * Close the connection gracefully
   */
  async close() {
    try {
      if (this.connected) {
        await this.sendCommand("QUIT", 221);
      }
    } catch (e) {
      this.log(`Error during QUIT: ${e.message}`, true);
    } finally {
      if (this.socket) {
        this.socket.destroy();
        this.socket = null;
        this.connected = false;
      }
    }
  }
};
var MikroMail = class {
  smtpClient;
  config;
  constructor(options) {
    const config = new Configuration(options).get();
    const smtpClient = new SMTPClient(config);
    this.smtpClient = smtpClient;
    this.config = config;
  }
  /**
   * Sends an email to valid domains.
   */
  async send(emailOptions) {
    try {
      const recipients = Array.isArray(emailOptions.to) ? emailOptions.to : [emailOptions.to];
      if (!this.config.skipMXRecordCheck) {
        for (const recipient of recipients) {
          const hasMXRecords = await verifyEmailDomain(recipient);
          if (!hasMXRecords)
            console.error(
              `Warning: No MX records found for recipient domain: ${recipient}`
            );
        }
      }
      const result = await this.smtpClient.sendEmail(emailOptions);
      if (result.success) console.log(`Message ID: ${result.messageId}`);
      else console.error(`Failed to send email: ${result.error}`);
      await this.smtpClient.close();
    } catch (error) {
      console.error(
        "Error in email sending process:",
        error.message
      );
    }
  }
};

// ../mikroauth/src/providers/MikroMailProvider.ts
var MikroMailProvider = class {
  email;
  sender;
  constructor(config) {
    this.sender = config.user;
    this.email = new MikroMail({ config });
  }
  /**
   * @description Send an email using the MikroMail provider.
   */
  async sendMail(message) {
    await this.email.send({
      from: this.sender,
      to: message.to,
      cc: message.cc,
      bcc: message.bcc,
      subject: message.subject,
      text: message.text,
      html: message.html
    });
  }
};

// ../mikroauth/src/providers/ResendProvider.ts
var ResendProvider = class {
  apiKey;
  debug;
  constructor(config) {
    if (!config.apiKey) {
      throw new Error("ResendProvider requires an apiKey");
    }
    this.apiKey = config.apiKey;
    this.debug = config.debug ?? false;
  }
  /**
   * @description Send an email using the Resend API.
   */
  async sendMail(message) {
    const endpoint = "https://api.resend.com/emails";
    const body = {
      from: message.from,
      to: Array.isArray(message.to) ? message.to : [message.to],
      subject: message.subject,
      html: message.html,
      text: message.text,
      ...message.cc && {
        cc: Array.isArray(message.cc) ? message.cc : [message.cc]
      },
      ...message.bcc && {
        bcc: Array.isArray(message.bcc) ? message.bcc : [message.bcc]
      }
    };
    if (this.debug) {
      console.log("[ResendProvider] Sending email:", {
        endpoint,
        to: body.to,
        subject: body.subject
      });
    }
    const response = await fetch(endpoint, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${this.apiKey}`,
        "Content-Type": "application/json"
      },
      body: JSON.stringify(body)
    });
    if (!response.ok) {
      const errorData = await response.json().catch(() => ({}));
      const error = new Error(
        `Resend API error: ${response.status} ${response.statusText}`
      );
      error.status = response.status;
      error.response = errorData;
      if (this.debug) {
        console.error("[ResendProvider] Error:", error);
      }
      throw error;
    }
    const result = await response.json();
    if (this.debug) {
      console.log("[ResendProvider] Email sent successfully:", result);
    }
  }
};

// ../mikroauth/src/providers/BrevoProvider.ts
var BrevoProvider = class {
  apiKey;
  debug;
  constructor(config) {
    if (!config.apiKey) {
      throw new Error("BrevoProvider requires an apiKey");
    }
    this.apiKey = config.apiKey;
    this.debug = config.debug ?? false;
  }
  /**
   * @description Send an email using the Brevo API.
   */
  async sendMail(message) {
    const endpoint = "https://api.brevo.com/v3/smtp/email";
    const senderMatch = message.from.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
    const senderName = senderMatch?.[1]?.trim() || "";
    const senderEmail = senderMatch?.[2]?.trim() || message.from;
    const toArray = Array.isArray(message.to) ? message.to : [message.to];
    const to = toArray.map((recipient) => {
      const match = recipient.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
      return {
        email: match?.[2]?.trim() || recipient,
        ...match?.[1] && { name: match[1].trim() }
      };
    });
    const body = {
      sender: {
        email: senderEmail,
        ...senderName && { name: senderName }
      },
      to,
      subject: message.subject,
      htmlContent: message.html,
      textContent: message.text
    };
    if (message.cc) {
      const ccArray = Array.isArray(message.cc) ? message.cc : [message.cc];
      body.cc = ccArray.map((recipient) => {
        const match = recipient.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
        return {
          email: match?.[2]?.trim() || recipient,
          ...match?.[1] && { name: match[1].trim() }
        };
      });
    }
    if (message.bcc) {
      const bccArray = Array.isArray(message.bcc) ? message.bcc : [message.bcc];
      body.bcc = bccArray.map((recipient) => {
        const match = recipient.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
        return {
          email: match?.[2]?.trim() || recipient,
          ...match?.[1] && { name: match[1].trim() }
        };
      });
    }
    if (this.debug) {
      console.log("[BrevoProvider] Sending email:", {
        endpoint,
        to: body.to,
        subject: body.subject
      });
    }
    const response = await fetch(endpoint, {
      method: "POST",
      headers: {
        "api-key": this.apiKey,
        "content-type": "application/json",
        accept: "application/json"
      },
      body: JSON.stringify(body)
    });
    if (!response.ok) {
      const errorData = await response.json().catch(() => ({}));
      const error = new Error(
        `Brevo API error: ${response.status} ${response.statusText}`
      );
      error.status = response.status;
      error.response = errorData;
      if (this.debug) {
        console.error("[BrevoProvider] Error:", error);
      }
      throw error;
    }
    const result = await response.json();
    if (this.debug) {
      console.log("[BrevoProvider] Email sent successfully:", result);
    }
  }
};

// ../mikroauth/src/providers/PostmarkProvider.ts
var PostmarkProvider = class {
  serverToken;
  messageStream;
  debug;
  constructor(config) {
    if (!config.serverToken) {
      throw new Error("PostmarkProvider requires a serverToken");
    }
    this.serverToken = config.serverToken;
    this.messageStream = config.messageStream ?? "outbound";
    this.debug = config.debug ?? false;
  }
  /**
   * @description Send an email using the Postmark API.
   */
  async sendMail(message) {
    const endpoint = "https://api.postmarkapp.com/email";
    const body = {
      From: message.from,
      To: Array.isArray(message.to) ? message.to.join(",") : message.to,
      Subject: message.subject,
      HtmlBody: message.html,
      TextBody: message.text,
      MessageStream: this.messageStream
    };
    if (message.cc) {
      body.Cc = Array.isArray(message.cc) ? message.cc.join(",") : message.cc;
    }
    if (message.bcc) {
      body.Bcc = Array.isArray(message.bcc) ? message.bcc.join(",") : message.bcc;
    }
    if (this.debug) {
      console.log("[PostmarkProvider] Sending email:", {
        endpoint,
        To: body.To,
        Subject: body.Subject
      });
    }
    const response = await fetch(endpoint, {
      method: "POST",
      headers: {
        "X-Postmark-Server-Token": this.serverToken,
        "Content-Type": "application/json",
        Accept: "application/json"
      },
      body: JSON.stringify(body)
    });
    if (!response.ok) {
      const errorData = await response.json().catch(() => ({}));
      const error = new Error(
        `Postmark API error: ${response.status} ${response.statusText}`
      );
      error.status = response.status;
      error.response = errorData;
      if (this.debug) {
        console.error("[PostmarkProvider] Error:", error);
      }
      throw error;
    }
    const result = await response.json();
    if (this.debug) {
      console.log("[PostmarkProvider] Email sent successfully:", result);
    }
  }
};

// ../mikroauth/src/providers/SendGridProvider.ts
var SendGridProvider = class {
  apiKey;
  debug;
  constructor(config) {
    if (!config.apiKey) {
      throw new Error("SendGridProvider requires an apiKey");
    }
    this.apiKey = config.apiKey;
    this.debug = config.debug ?? false;
  }
  /**
   * @description Send an email using the SendGrid v3 API.
   */
  async sendMail(message) {
    const endpoint = "https://api.sendgrid.com/v3/mail/send";
    const fromMatch = message.from.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
    const fromName = fromMatch?.[1]?.trim();
    const fromEmail = fromMatch?.[2]?.trim() || message.from;
    const toArray = Array.isArray(message.to) ? message.to : [message.to];
    const to = toArray.map((recipient) => {
      const match = recipient.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
      return {
        email: match?.[2]?.trim() || recipient,
        ...match?.[1] && { name: match[1].trim() }
      };
    });
    const body = {
      personalizations: [
        {
          to
        }
      ],
      from: {
        email: fromEmail,
        ...fromName && { name: fromName }
      },
      subject: message.subject,
      content: []
    };
    if (message.text) {
      body.content.push({
        type: "text/plain",
        value: message.text
      });
    }
    if (message.html) {
      body.content.push({
        type: "text/html",
        value: message.html
      });
    }
    if (message.cc) {
      const ccArray = Array.isArray(message.cc) ? message.cc : [message.cc];
      const cc = ccArray.map((recipient) => {
        const match = recipient.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
        return {
          email: match?.[2]?.trim() || recipient,
          ...match?.[1] && { name: match[1].trim() }
        };
      });
      body.personalizations[0].cc = cc;
    }
    if (message.bcc) {
      const bccArray = Array.isArray(message.bcc) ? message.bcc : [message.bcc];
      const bcc = bccArray.map((recipient) => {
        const match = recipient.match(/^(?:"?([^"]*)"?\s)?<?([^>]+)>?$/);
        return {
          email: match?.[2]?.trim() || recipient,
          ...match?.[1] && { name: match[1].trim() }
        };
      });
      body.personalizations[0].bcc = bcc;
    }
    if (this.debug) {
      console.log("[SendGridProvider] Sending email:", {
        endpoint,
        to: body.personalizations[0].to,
        subject: body.subject
      });
    }
    const response = await fetch(endpoint, {
      method: "POST",
      headers: {
        Authorization: `Bearer ${this.apiKey}`,
        "Content-Type": "application/json"
      },
      body: JSON.stringify(body)
    });
    if (!response.ok) {
      const errorData = await response.json().catch(() => ({}));
      const error = new Error(
        `SendGrid API error: ${response.status} ${response.statusText}`
      );
      error.status = response.status;
      error.response = errorData;
      if (this.debug) {
        console.error("[SendGridProvider] Error:", error);
      }
      throw error;
    }
    if (this.debug) {
      console.log("[SendGridProvider] Email sent successfully");
    }
  }
};

// ../mikroauth/src/providers/AWSESProvider.ts
import { createHash, createHmac } from "node:crypto";
var AWSESProvider = class {
  accessKeyId;
  secretAccessKey;
  region;
  debug;
  constructor(config) {
    if (!config.accessKeyId || !config.secretAccessKey || !config.region) {
      throw new Error(
        "AWSESProvider requires accessKeyId, secretAccessKey, and region"
      );
    }
    this.accessKeyId = config.accessKeyId;
    this.secretAccessKey = config.secretAccessKey;
    this.region = config.region;
    this.debug = config.debug ?? false;
  }
  /**
   * @description Send an email using the AWS SES v2 API.
   */
  async sendMail(message) {
    const endpoint = `https://email.${this.region}.amazonaws.com/v2/email/outbound-emails`;
    const toAddresses = Array.isArray(message.to) ? message.to : [message.to];
    const ccAddresses = message.cc ? Array.isArray(message.cc) ? message.cc : [message.cc] : void 0;
    const bccAddresses = message.bcc ? Array.isArray(message.bcc) ? message.bcc : [message.bcc] : void 0;
    const body = {
      FromEmailAddress: message.from,
      Destination: {
        ToAddresses: toAddresses,
        ...ccAddresses && { CcAddresses: ccAddresses },
        ...bccAddresses && { BccAddresses: bccAddresses }
      },
      Content: {
        Simple: {
          Subject: {
            Data: message.subject,
            Charset: "UTF-8"
          },
          Body: {
            ...message.text && {
              Text: {
                Data: message.text,
                Charset: "UTF-8"
              }
            },
            ...message.html && {
              Html: {
                Data: message.html,
                Charset: "UTF-8"
              }
            }
          }
        }
      }
    };
    const bodyString = JSON.stringify(body);
    const date = /* @__PURE__ */ new Date();
    const amzDate = date.toISOString().replace(/[:-]|\.\d{3}/g, "");
    const dateStamp = amzDate.substring(0, 8);
    const headers = {
      "content-type": "application/json",
      host: `email.${this.region}.amazonaws.com`,
      "x-amz-date": amzDate
    };
    const signedHeaders = Object.keys(headers).sort().join(";");
    const canonicalHeaders = Object.keys(headers).sort().map((key) => `${key}:${headers[key]}`).join("\n");
    const payloadHash = this.sha256(bodyString);
    const canonicalRequest = [
      "POST",
      "/v2/email/outbound-emails",
      "",
      canonicalHeaders,
      "",
      signedHeaders,
      payloadHash
    ].join("\n");
    const algorithm = "AWS4-HMAC-SHA256";
    const credentialScope = `${dateStamp}/${this.region}/ses/aws4_request`;
    const stringToSign = [
      algorithm,
      amzDate,
      credentialScope,
      this.sha256(canonicalRequest)
    ].join("\n");
    const signingKey = this.getSignatureKey(
      this.secretAccessKey,
      dateStamp,
      this.region,
      "ses"
    );
    const signature = this.hmacSha256(signingKey, stringToSign).toString("hex");
    const authorizationHeader = `${algorithm} Credential=${this.accessKeyId}/${credentialScope}, SignedHeaders=${signedHeaders}, Signature=${signature}`;
    if (this.debug) {
      console.log("[AWSESProvider] Sending email:", {
        endpoint,
        to: toAddresses,
        subject: message.subject
      });
    }
    const response = await fetch(endpoint, {
      method: "POST",
      headers: {
        ...headers,
        Authorization: authorizationHeader
      },
      body: bodyString
    });
    if (!response.ok) {
      const errorData = await response.text().catch(() => "");
      const error = new Error(
        `AWS SES API error: ${response.status} ${response.statusText}`
      );
      error.status = response.status;
      error.response = errorData;
      if (this.debug) {
        console.error("[AWSESProvider] Error:", error);
      }
      throw error;
    }
    const result = await response.json();
    if (this.debug) {
      console.log("[AWSESProvider] Email sent successfully:", result);
    }
  }
  /**
   * @description Calculate SHA256 hash.
   */
  sha256(data) {
    return createHash("sha256").update(data).digest("hex");
  }
  /**
   * @description Calculate HMAC SHA256.
   */
  hmacSha256(key, data) {
    return createHmac("sha256", key).update(data).digest();
  }
  /**
   * @description Get signing key for AWS Signature V4.
   */
  getSignatureKey(key, dateStamp, regionName, serviceName) {
    const kDate = this.hmacSha256(`AWS4${key}`, dateStamp);
    const kRegion = this.hmacSha256(kDate, regionName);
    const kService = this.hmacSha256(kRegion, serviceName);
    const kSigning = this.hmacSha256(kService, "aws4_request");
    return kSigning;
  }
};
export {
  AWSESProvider,
  BrevoProvider,
  InMemoryEmailProvider,
  InMemoryStorageProvider,
  MikroAuth,
  MikroMailProvider,
  PikoDBProvider,
  PostmarkProvider,
  ResendProvider,
  SendGridProvider
};
