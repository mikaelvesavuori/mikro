// ../mikrolog/src/domain/entities/MikroLog.ts
import { randomUUID } from "node:crypto";
var MikroLog = class _MikroLog {
  static instance;
  static metadataConfig = {};
  static event = {};
  static context = {};
  static correlationId;
  static debugSamplingLevel;
  static isDebugLogSampled;
  static metadataProvider;
  nextLogEnrichment;
  transport;
  formatter;
  static logBuffer = [];
  constructor() {
    _MikroLog.metadataConfig = {};
    _MikroLog.event = {};
    _MikroLog.context = {};
    _MikroLog.correlationId = "";
    _MikroLog.debugSamplingLevel = this.initDebugSampleLevel();
    _MikroLog.isDebugLogSampled = true;
    _MikroLog.metadataProvider = null;
    _MikroLog.logBuffer = [];
    this.nextLogEnrichment = {};
    this.transport = null;
    this.formatter = {
      format: (log) => `${JSON.stringify(log)}
`
    };
  }
  /**
   * @description This instantiates `MikroLog`. In order to be able
   * to "remember" event and context we use a singleton pattern to
   * reuse the same logical instance.
   *
   * If the `start` method receives any input, that input will
   * overwrite any existing metadata, event, and context.
   *
   * If you want to "add" to these, you should instead call
   * `enrich()` and pass in your additional data there.
   */
  static start(input) {
    if (!_MikroLog.instance) _MikroLog.instance = new _MikroLog();
    _MikroLog.metadataConfig = input?.metadataConfig || _MikroLog.metadataConfig;
    _MikroLog.event = input?.event || _MikroLog.event;
    _MikroLog.context = input?.context || _MikroLog.context;
    if (input?.metadataProvider) _MikroLog.metadataProvider = input.metadataProvider;
    _MikroLog.correlationId = input?.correlationId || _MikroLog.correlationId || process.env.CORRELATION_ID || "";
    return _MikroLog.instance;
  }
  /**
   * @description An emergency mechanism if you absolutely need to
   * reset the instance to its empty default state.
   */
  static reset() {
    _MikroLog.instance = new _MikroLog();
  }
  /**
   * @description Enrich MikroLog with metadata, event and/or context.
   * The `event` and `context` values are forwarded to the configured
   * metadata provider (if any) for dynamic metadata extraction.
   */
  static enrich(input) {
    _MikroLog.metadataConfig = Object.assign(_MikroLog.metadataConfig, input.metadataConfig || {});
    _MikroLog.event = Object.assign(_MikroLog.event, input.event || {});
    _MikroLog.context = Object.assign(_MikroLog.context, input.context || {});
    if (input.metadataProvider) _MikroLog.metadataProvider = input.metadataProvider;
    _MikroLog.correlationId = input?.correlationId || _MikroLog.correlationId || process.env.CORRELATION_ID || "";
  }
  /**
   * @description If you want a one-time root-level enrichment, you can do:
   *
   * ```
   * const logger = MikroLog.start();
   * logger.enrichNext({ someId: '123456789abcdefghi' });
   * logger.info('Ping!'); // Enrichment is present on log
   * logger.info('Ping!'); // Enrichment is no longer present
   * ```
   *
   * You can also use nested objects:
   * ```
   * logger.enrichNext({ myObject: { myValue: 'Something here', otherValue: 'Something else' } });
   * ```
   */
  enrichNext(input) {
    this.nextLogEnrichment = input;
  }
  /**
   * @description Set correlation ID manually, for example for use in cross-boundary calls.
   *
   * This value will be propagated to all future logs.
   */
  setCorrelationId(correlationId) {
    _MikroLog.correlationId = correlationId;
  }
  /**
   * @description Set the metadata provider used to extract dynamic metadata.
   * Pass an `AwsLambdaMetadataProvider` for AWS Lambda environments, or
   * implement your own `MetadataProvider` for other runtimes.
   */
  setMetadataProvider(provider) {
    _MikroLog.metadataProvider = provider;
  }
  /**
   * @description Set the formatter used to serialize log records before
   * writing them to stdout. The default formatter outputs newline-delimited
   * JSON. Use `PrettyFormatter` for human-readable console output.
   */
  setFormatter(formatter) {
    this.formatter = formatter;
  }
  /**
   * @description Set sampling rate of `DEBUG` logs.
   */
  setDebugSamplingRate(samplingPercent) {
    let fixedValue = samplingPercent;
    if (typeof samplingPercent !== "number") return _MikroLog.debugSamplingLevel;
    if (samplingPercent < 0) fixedValue = 0;
    if (samplingPercent > 100) fixedValue = 100;
    _MikroLog.debugSamplingLevel = fixedValue;
    return fixedValue;
  }
  /**
   * @description Check if MikroLog has sampled the last log.
   * Will only return true value _after_ having output an actual `DEBUG` log.
   */
  isDebugLogSampled() {
    return _MikroLog.isDebugLogSampled;
  }
  /**
   * @description Set a custom transport.
   * @example
   * const transport = new AxiomTransport({
   *   auth: process.env.AXIOM_API_KEY,
   *   dataset: 'my_dataset'
   * });
   * logger.setTransport(transport);
   */
  setTransport(transport) {
    this.transport = transport;
  }
  /**
   * @description Flush ("send") logs to the external transport.
   * Nothing happens if you don't have a transport or logs.
   *
   * To avoid doing this all the time and adding latency, simply
   * run this at the end of your function invocation to send
   * all buffered logs at once.
   */
  async flushLogs() {
    if (this.transport && _MikroLog.logBuffer.length > 0)
      await this.transport.flush(_MikroLog.logBuffer);
    _MikroLog.logBuffer = [];
  }
  /**
   * @description Output a `DEBUG` log. Message may be string or object.
   * This will respect whatever sampling rate is currently set.
   * @example logger.debug('My message!');
   */
  debug(message, httpStatusCode) {
    const createdLog = this.createLog({
      message,
      level: "DEBUG",
      httpStatusCode: httpStatusCode || 200
    });
    if (this.shouldSampleLog()) this.writeLog(createdLog);
    return createdLog;
  }
  /**
   * @description Alias for `Logger.log()`. Message may be string or object.
   * @example logger.info('My message!');
   */
  info(message, httpStatusCode) {
    return this.log(message, httpStatusCode);
  }
  /**
   * @description Output an informational-level log. Message may be string or object.
   * @example logger.log('My message!');
   */
  log(message, httpStatusCode) {
    const createdLog = this.createLog({
      message,
      level: "INFO",
      httpStatusCode: httpStatusCode || 200
    });
    this.writeLog(createdLog);
    return createdLog;
  }
  /**
   * @description Output a warning-level log. Message may be string or object.
   * @example logger.warn('My message!');
   */
  warn(message, httpStatusCode) {
    const createdLog = this.createLog({
      message,
      level: "WARN",
      httpStatusCode: httpStatusCode || 200
    });
    this.writeLog(createdLog);
    return createdLog;
  }
  /**
   * @description Output an error-level log. Message may be string or object.
   * @example logger.error('My message!');
   */
  error(message, httpStatusCode) {
    const createdLog = this.createLog({
      message,
      level: "ERROR",
      httpStatusCode: httpStatusCode || 400
    });
    this.writeLog(createdLog);
    return createdLog;
  }
  /**
   * @description Initialize the debug sample rate.
   * Only accepts numbers or strings that can convert to numbers.
   * The default is to use all `DEBUG` logs (i.e. `100` percent).
   */
  initDebugSampleLevel() {
    const envValue = process.env.MIKROLOG_SAMPLE_RATE;
    if (envValue) {
      const isNumeric = !Number.isNaN(envValue) && !Number.isNaN(Number.parseFloat(envValue));
      if (isNumeric) return Number.parseFloat(envValue);
    }
    return 100;
  }
  /**
   * @description Get dynamic metadata.
   */
  produceDynamicMetadata() {
    const dynamicMetadata = this.getDynamicMetadata();
    const timeNow = Date.now();
    const metadata = {
      ...dynamicMetadata,
      id: randomUUID(),
      timestamp: new Date(timeNow).toISOString(),
      timestampEpoch: `${timeNow}`
    };
    return this.filterMetadata(metadata);
  }
  /**
   * @description Use the configured metadata provider to get dynamic metadata.
   * If no provider is set, returns an empty object (correlation ID is still
   * applied from manual setting or environment variable).
   */
  getDynamicMetadata() {
    const providerMetadata = _MikroLog.metadataProvider ? _MikroLog.metadataProvider.getMetadata({
      event: _MikroLog.event,
      context: _MikroLog.context
    }) : {};
    return {
      ...providerMetadata,
      correlationId: _MikroLog.correlationId || providerMetadata.correlationId
    };
  }
  /**
   * @description Filter metadata from empties.
   */
  filterMetadata(metadata) {
    const filteredMetadata = {};
    Object.entries(metadata).forEach((entry) => {
      const [key, value] = entry;
      if (value || value === false || value === 0) filteredMetadata[key] = value;
    });
    return filteredMetadata;
  }
  /**
   * @description Utility to check if a log should be sampled (written) based
   * on the currently set `debugSamplingLevel`. This uses a 0-100 scale.
   *
   * If the random number is lower than (or equal to) the sampling level,
   * then we may sample the log.
   */
  shouldSampleLog() {
    const logWillBeSampled = Math.random() * 100 <= _MikroLog.debugSamplingLevel;
    _MikroLog.isDebugLogSampled = logWillBeSampled;
    return logWillBeSampled;
  }
  /**
   * @description Write the log to stdout using the configured formatter
   * and push it into the log buffer for any transport.
   */
  writeLog(createdLog) {
    process.stdout.write(this.formatter.format(createdLog));
    _MikroLog.logBuffer.push(createdLog);
  }
  /**
   * @description Create the log envelope.
   */
  createLog(log) {
    const staticMetadata = JSON.parse(JSON.stringify(_MikroLog.metadataConfig));
    const redactedKeys = staticMetadata.redactedKeys ? staticMetadata.redactedKeys : void 0;
    const maskedValues = staticMetadata.maskedValues ? staticMetadata.maskedValues : void 0;
    if (redactedKeys) delete staticMetadata.redactedKeys;
    if (maskedValues) delete staticMetadata.maskedValues;
    const dynamicMetadata = this.produceDynamicMetadata();
    const logOutput = (() => {
      const output = {
        ...dynamicMetadata,
        ...staticMetadata,
        message: log.message,
        error: log.level === "ERROR",
        level: log.level,
        httpStatusCode: log.httpStatusCode
      };
      if (this.nextLogEnrichment && JSON.stringify(this.nextLogEnrichment) !== "{}")
        return { ...output, ...this.nextLogEnrichment };
      return output;
    })();
    this.nextLogEnrichment = {};
    const filteredOutput = this.filterOutput(logOutput, redactedKeys, maskedValues);
    return this.sortOutput(filteredOutput);
  }
  /**
   * @description This filters, redacts, and masks the log prior to actual output.
   */
  filterOutput(logOutput, redactedKeys, maskedValues) {
    const filteredOutput = {};
    const processEntry = (key, value, path = []) => {
      const fullPath = [...path, key].join(".");
      if (redactedKeys?.includes(fullPath)) return;
      if (maskedValues?.includes(fullPath)) {
        this.setNestedValue(filteredOutput, path, key, "MASKED");
        return;
      }
      if (typeof value === "object" && value !== null && !Array.isArray(value)) {
        Object.entries(value).forEach(([nestedKey, nestedValue]) => {
          processEntry(nestedKey, nestedValue, [...path, key]);
        });
      } else {
        if (value || value === 0 || value === false) {
          if (path.length) {
            this.setNestedValue(filteredOutput, path, key, value);
          } else {
            filteredOutput[key] = value;
          }
        }
      }
    };
    Object.entries(logOutput).forEach(([key, value]) => {
      processEntry(key, value);
    });
    return filteredOutput;
  }
  static PROTECTED_KEYS = /* @__PURE__ */ new Set(["__proto__", "prototype", "constructor"]);
  /**
   * @description Utility function to set a nested value in an object.
   * Protects against prototype pollution by refusing to traverse into,
   * or assign onto, keys that can reach the global `Object.prototype`.
   */
  setNestedValue(target, path, key, value) {
    let current = target;
    for (let i = 0; i < path.length; i++) {
      const segment = String(path[i]);
      if (_MikroLog.PROTECTED_KEYS.has(segment)) return;
      if (!current[segment] || typeof current[segment] !== "object") {
        current[segment] = {};
      }
      current = current[segment];
    }
    if (_MikroLog.PROTECTED_KEYS.has(String(key))) return;
    current[key] = value;
  }
  /**
   * @description Alphabetically sort the fields in the log object.
   */
  sortOutput(input) {
    const sortedOutput = {};
    Object.entries(input).sort().forEach(([key, value]) => {
      sortedOutput[key] = value;
    });
    return sortedOutput;
  }
};

// ../mikrolog/src/application/errors/TransportError.ts
var TransportError = class extends Error {
  constructor(message) {
    super(message);
    this.name = "TransportError";
    this.message = message;
    this.cause = { statusCode: 400 };
  }
};

// ../mikrolog/src/application/transports/Axiom.ts
var AxiomTransport = class {
  auth;
  dataset;
  constructor(input) {
    if (!input?.auth || !input?.dataset)
      throw new TransportError("Missing required one or more required inputs");
    this.auth = input.auth;
    this.dataset = input.dataset;
  }
  /**
   * @description Flush ("send") logs to Axiom.
   */
  async flush(logs) {
    const url = process.env.TRANSPORT_ENDPOINT ? (
      /* v8 ignore next */
      process.env.TRANSPORT_ENDPOINT
    ) : (
      /* v8 ignore next */
      `https://api.axiom.co/v1/datasets/${this.dataset}/ingest`
    );
    const response = await fetch(url, {
      headers: {
        Authorization: `Bearer ${this.auth}`,
        "Content-Type": "application/json"
      },
      method: "POST",
      body: JSON.stringify(logs)
    });
    if (!response.ok) {
      const errorDetails = await response.text();
      throw new TransportError(
        `Failed to flush logs: ${response.status} ${response.statusText} - ${errorDetails}`
      );
    }
  }
};

// ../mikrolog/src/application/metadata/AwsLambdaMetadataProvider.ts
import { createRequire } from "node:module";
var lazyRequire = typeof globalThis.require === "function" ? (
  /* v8 ignore next */
  globalThis.require
) : createRequire(import.meta.url);
var AwsLambdaMetadataProvider = class {
  isColdStart = true;
  getMetadataFn = null;
  loadGetMetadata() {
    if (this.getMetadataFn) return this.getMetadataFn;
    const mod = lazyRequire("aws-metadata-utils");
    const fn = mod.getMetadata;
    this.getMetadataFn = fn;
    return fn;
  }
  /**
   * @description Extract dynamic metadata from the AWS Lambda event
   * and context. On the first call `isColdStart` is `true`; on all
   * subsequent calls it is `false`.
   *
   * @throws if `aws-metadata-utils` is not installed. Install it with
   * `npm install aws-metadata-utils` (it is listed as an optional
   * dependency of mikrolog).
   */
  getMetadata(input) {
    const coldStart = this.isColdStart;
    if (coldStart) this.isColdStart = false;
    const getMetadata = this.loadGetMetadata();
    const metadata = getMetadata(input.event, input.context);
    return {
      ...metadata,
      isColdStart: coldStart
    };
  }
  /**
   * @description Reset the cold-start state. Useful in test environments
   * or when you want to manually control cold-start detection.
   */
  reset() {
    this.isColdStart = true;
  }
};

// ../mikrolog/src/application/formatters/JsonFormatter.ts
var JsonFormatter = class {
  format(log) {
    return `${JSON.stringify(log)}
`;
  }
};

// ../mikrolog/src/application/formatters/PrettyFormatter.ts
var PrettyFormatter = class {
  colorize;
  constructor(options) {
    this.colorize = options?.colorize ?? true;
  }
  color(level, text) {
    if (!this.colorize) return text;
    const colors = {
      ERROR: "\x1B[31m",
      WARN: "\x1B[33m",
      INFO: "\x1B[36m",
      DEBUG: "\x1B[90m"
    };
    const reset = "\x1B[0m";
    const color = colors[level] || "";
    return `${color}${text}${reset}`;
  }
  format(log) {
    const level = (log.level || "INFO").padEnd(5);
    const timestamp = log.timestamp || "";
    const message = typeof log.message === "string" ? log.message : JSON.stringify(log.message);
    const knownKeys = /* @__PURE__ */ new Set([
      "level",
      "timestamp",
      "timestampEpoch",
      "message",
      "error",
      "httpStatusCode",
      "id"
    ]);
    const extras = Object.entries(log).filter(([key]) => !knownKeys.has(key)).map(([key, value]) => `${key}=${JSON.stringify(value)}`).join(" ");
    const line = extras ? `${level}  ${timestamp}  ${message}  ${extras}` : `${level}  ${timestamp}  ${message}`;
    return `${this.color(log.level || "INFO", line)}
`;
  }
};
export {
  AwsLambdaMetadataProvider,
  AxiomTransport,
  JsonFormatter,
  MikroLog,
  PrettyFormatter
};
