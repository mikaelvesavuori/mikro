// src/MikroServe.ts
import { readFileSync as readFileSync2 } from "node:fs";
import http from "node:http";
import http2 from "node:http2";
import https from "node:https";

// node_modules/mikroconf/lib/chunk-LAOWVQMW.mjs
var ValidationError = class extends Error {
  constructor(message) {
    super(message || "Validation did not pass");
    this.name = "ValidationError";
    this.cause = { statusCode: 400 };
  }
};

// node_modules/mikroconf/lib/chunk-6MWNNO6U.mjs
import { existsSync, readFileSync } from "fs";
var UNSAFE_KEYS = /* @__PURE__ */ new Set(["__proto__", "constructor", "prototype"]);
var isPlainObject = (value) => typeof value === "object" && value !== null && !Array.isArray(value);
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
    for (const key of Object.keys(source)) {
      if (UNSAFE_KEYS.has(key)) continue;
      const sourceValue = source[key];
      if (sourceValue === void 0) continue;
      if (isPlainObject(sourceValue) && isPlainObject(result[key])) {
        result[key] = this.deepMerge(result[key], sourceValue);
      } else {
        result[key] = sourceValue;
      }
    }
    return result;
  }
  /**
   * @description Sets a value at a nested path in an object.
   */
  setValueAtPath(obj, path, value) {
    const parts = path.split(".");
    for (const part of parts) {
      if (UNSAFE_KEYS.has(part))
        throw new ValidationError(`Refusing to set unsafe path segment "${part}" in "${path}"`);
    }
    let current = obj;
    for (let i = 0; i < parts.length - 1; i++) {
      const part = parts[i];
      if (current[part] === null || typeof current[part] !== "object") current[part] = {};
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
      if (UNSAFE_KEYS.has(part)) return void 0;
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

// node_modules/mikroconf/lib/chunk-OCFH3FON.mjs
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

// src/RateLimiter.ts
var RateLimiter = class {
  requests = /* @__PURE__ */ new Map();
  limit;
  windowMs;
  constructor(limit = 100, windowSeconds = 60) {
    this.limit = limit;
    this.windowMs = windowSeconds * 1e3;
    const interval = setInterval(() => this.cleanup(), this.windowMs);
    interval.unref?.();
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

// src/Router.ts
import { URL } from "node:url";

// src/utils/binaryStream.ts
import fs from "node:fs";
var DEFAULT_CHUNK = 64 * 1024;
function binaryStream(options) {
  const { res, path } = options;
  const contentType = options.contentType ?? "application/octet-stream";
  const status = options.status ?? 200;
  const chunkSize = options.chunkSize ?? DEFAULT_CHUNK;
  const size = fs.statSync(path).size;
  const fd = fs.openSync(path, "r");
  res.writeHead(status, {
    "Content-Type": contentType,
    Connection: "close"
  });
  let offset = 0;
  const readChunk = () => {
    const len = Math.min(chunkSize, size - offset);
    const buf = Buffer.alloc(len);
    let read = 0;
    while (read < len) {
      const n = fs.readSync(fd, buf, read, len - read, offset + read);
      if (n <= 0) break;
      read += n;
    }
    offset += read;
    return read === len ? buf : buf.subarray(0, read);
  };
  const closeAndEnd = () => {
    try {
      fs.closeSync(fd);
    } catch {
    }
    res.end();
  };
  const pump = () => {
    try {
      res.write(readChunk());
    } catch {
      closeAndEnd();
      return;
    }
    if (offset < size) setTimeout(pump, 0);
    else closeAndEnd();
  };
  res.write(readChunk());
  if (offset < size) setTimeout(pump, 0);
  else closeAndEnd();
  return { statusCode: status, body: null, _handled: true };
}

// src/Router.ts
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
        const rawValue = match[index + 1] || "";
        try {
          params[name] = decodeURIComponent(rawValue);
        } catch {
          params[name] = rawValue;
        }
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
      binaryStream: (path2, contentType = "application/octet-stream", status = 200) => binaryStream({ res, path: path2, contentType, status }),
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
          binaryStream: (path2, contentType = "application/octet-stream") => binaryStream({ res, path: path2, contentType, status: code }),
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
   * @description Escape characters that have a special meaning in regular expressions.
   */
  escapeRegExp(value) {
    return value.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  }
  /**
   * @description Create a regex pattern for path matching.
   */
  createPathPattern(path) {
    const paramNames = [];
    const isWildcard = path.endsWith("/*");
    const segmentSource = isWildcard ? path.slice(0, -2) : path;
    let pattern = "";
    let lastIndex = 0;
    for (const match of segmentSource.matchAll(/\/:[^/]+/g)) {
      const index = match.index ?? 0;
      pattern += this.escapeRegExp(segmentSource.slice(lastIndex, index));
      paramNames.push(match[0].slice(2));
      pattern += "/([^/]+)";
      lastIndex = index + match[0].length;
    }
    pattern += this.escapeRegExp(segmentSource.slice(lastIndex));
    if (isWildcard) {
      pattern += "(?:/(.*))?";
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

// src/utils/configDefaults.ts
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

// src/config.ts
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

// src/utils/multipartParser.ts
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
function sanitizeFilename(filename) {
  const base = filename.replace(/\\/g, "/").split("/").filter((segment) => segment !== "" && segment !== "." && segment !== "..").pop()?.split("").filter((char) => {
    const code = char.charCodeAt(0);
    return code >= 32 && code !== 127;
  }).join("").trim();
  return base || "unnamed";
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
      const filenameMatch = disposition.match(/filename="([^"]*)"/);
      if (filenameMatch) {
        filename = sanitizeFilename(filenameMatch[1]);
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

// src/MikroServe.ts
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
    const { port, host } = this.config;
    this.setupGracefulShutdown(server);
    server.listen(port, host, () => {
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
      if (req.method === "OPTIONS" && req.headers["access-control-request-method"]) {
        return this.respond(res, { statusCode: 204, body: null });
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
    const { allowedDomains = ["*"] } = this.config;
    if (!origin || allowedDomains.length === 0)
      res.setHeader("Access-Control-Allow-Origin", "*");
    else if (allowedDomains.includes("*"))
      res.setHeader("Access-Control-Allow-Origin", "*");
    else if (allowedDomains.includes(origin)) {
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
    Object.entries(securityHeaders).forEach(([name, value]) => {
      res.setHeader(name, value);
    });
  }
  /**
   * @description Sends a response with appropriate headers.
   */
  respond(res, response) {
    try {
      const isDestroyed = res.destroyed === true || res.writableEnded === true || typeof res.writableFinished === "boolean" && res.writableFinished === true;
      if (isDestroyed) return;
      const headers = {
        ...response.headers || {}
      };
      const headerNames = Object.keys(headers).map(
        (name) => name.toLowerCase()
      );
      const getExistingHeader = (name) => {
        if (typeof res.getHeader === "function")
          return res.getHeader(name);
        return Object.entries(headers).find(
          ([key]) => key.toLowerCase() === name
        )?.[1];
      };
      const isJsonBody = !response.isRaw && response.body !== null && response.body !== void 0 && typeof response.body === "object" && !Buffer.isBuffer(response.body);
      if (isJsonBody && !headerNames.includes("content-type") && getExistingHeader("content-type") === void 0)
        headers["Content-Type"] = "application/json; charset=utf-8";
      let payload = null;
      if (response.body === null || response.body === void 0) payload = null;
      else if (response.isRaw)
        payload = Buffer.isBuffer(response.body) || typeof response.body === "string" ? response.body : Buffer.from(String(response.body));
      else if (typeof response.body === "string") payload = response.body;
      else if (Buffer.isBuffer(response.body)) payload = response.body;
      else payload = JSON.stringify(response.body);
      if (payload !== null && !headerNames.includes("content-length") && getExistingHeader("content-length") === void 0)
        headers["Content-Length"] = Buffer.byteLength(payload).toString();
      const anyRes = res;
      if (typeof anyRes.writeHead !== "function" || typeof anyRes.end !== "function") {
        console.warn(
          "Unexpected response object type without writeHead/end methods"
        );
        return;
      }
      anyRes.writeHead(response.statusCode, headers);
      if (payload === null) anyRes.end();
      else anyRes.end(payload);
    } catch (error) {
      console.warn(`Failed to send response: ${error?.message || error}`);
    }
  }
  /**
   * @description Sets up graceful shutdown handlers for a server.
   */
  setupGracefulShutdown(server) {
    let shuttingDown = false;
    const shutdown = (error) => {
      if (shuttingDown) return;
      shuttingDown = true;
      console.log("Shutting down MikroServe server...");
      if (error) console.error("Error:", error);
      this.cleanupShutdownHandlers();
      const forceExitTimer = setTimeout(() => {
        console.error("Graceful shutdown timed out, forcing exit");
        process.exit(error ? 1 : 0);
      }, 1e4);
      forceExitTimer.unref();
      server.close(() => {
        clearTimeout(forceExitTimer);
        console.log("Server closed successfully");
        if (process.env.NODE_ENV !== "test" && process.env.VITEST !== "true") {
          setImmediate(() => process.exit(error ? 1 : 0));
        }
      });
      const closeIdleConnections = server.closeIdleConnections;
      if (typeof closeIdleConnections === "function")
        closeIdleConnections.call(server);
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
export {
  MikroServe
};
