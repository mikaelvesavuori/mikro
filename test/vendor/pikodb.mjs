// src/domain/PikoDB.ts
import { existsSync, mkdirSync, readdirSync } from "node:fs";
import {
  open as open2,
  readFile,
  rename as rename2,
  unlink as unlink2
} from "node:fs/promises";
import { join, resolve } from "node:path";

// src/interfaces/Dictionary.ts
import { createHash } from "node:crypto";
function processDictionary(dict) {
  if (!dict.deflate && !dict.inflate) {
    throw new Error(
      "Dictionary must provide either deflate or inflate mapping"
    );
  }
  if (dict.deflate && dict.inflate) {
    throw new Error(
      "Dictionary should provide only one of deflate or inflate (not both). The inverse will be auto-generated."
    );
  }
  const deflate = dict.deflate ? validateMapping(dict.deflate, "deflate") : invertMapping(validateMapping(dict.inflate ?? {}, "inflate"));
  const inflate = dict.inflate ? validateMapping(dict.inflate, "inflate") : invertMapping(deflate);
  return {
    deflate,
    inflate,
    hash: hashMapping(deflate)
  };
}
function transformValue(value, mapping) {
  if (value === null || value === void 0) return value;
  if (typeof value !== "object") return value;
  if (Array.isArray(value))
    return value.map((item) => transformValue(item, mapping));
  const transformed = {};
  for (const [key, val] of Object.entries(value)) {
    const newKey = mapping[key] || key;
    if (Object.hasOwn(transformed, newKey)) {
      throw new Error(
        `Dictionary key collision: "${key}" maps to existing key "${newKey}"`
      );
    }
    transformed[newKey] = transformValue(val, mapping);
  }
  return transformed;
}
function validateMapping(mapping, mappingName) {
  const validated = {};
  const values = /* @__PURE__ */ new Set();
  for (const [key, value] of Object.entries(mapping)) {
    if (!key || typeof key !== "string")
      throw new Error(
        `Dictionary ${mappingName} keys must be non-empty strings`
      );
    if (!value || typeof value !== "string") {
      throw new Error(
        `Dictionary ${mappingName} values must be non-empty strings`
      );
    }
    if (values.has(value)) {
      throw new Error(
        `Dictionary ${mappingName} value "${value}" is used more than once`
      );
    }
    values.add(value);
    validated[key] = value;
  }
  return validated;
}
function invertMapping(mapping) {
  const inverted = {};
  for (const [key, value] of Object.entries(mapping)) inverted[value] = key;
  return inverted;
}
function hashMapping(mapping) {
  const ordered = Object.keys(mapping).sort().map((key) => [key, mapping[key]]);
  return createHash("sha256").update(JSON.stringify(ordered)).digest("hex").slice(0, 16);
}

// src/utils/validation.ts
function validateTableName(tableName) {
  if (!tableName || typeof tableName !== "string")
    throw new Error("Table name must be a non-empty string");
  if (tableName.length > 255)
    throw new Error("Table name must not exceed 255 characters");
  if (tableName.includes("/") || tableName.includes("\\"))
    throw new Error("Table name must not contain path separators");
  if (tableName.includes(".."))
    throw new Error('Table name must not contain ".."');
  if (tableName.startsWith("."))
    throw new Error('Table name must not start with "."');
  if (tableName.includes("\0"))
    throw new Error("Table name must not contain null bytes");
  const reservedNames = [
    "CON",
    "PRN",
    "AUX",
    "NUL",
    "COM1",
    "COM2",
    "COM3",
    "COM4",
    "COM5",
    "COM6",
    "COM7",
    "COM8",
    "COM9",
    "LPT1",
    "LPT2",
    "LPT3",
    "LPT4",
    "LPT5",
    "LPT6",
    "LPT7",
    "LPT8",
    "LPT9"
  ];
  if (reservedNames.includes(tableName.toUpperCase()))
    throw new Error(`Table name "${tableName}" is reserved by the filesystem`);
}
function validateKey(key) {
  if (key === void 0 || key === null) throw new Error("Key must be defined");
  if (typeof key !== "string") throw new Error("Key must be a string");
  if (key.length === 0) throw new Error("Key must not be empty");
  if (key.length > 1024) throw new Error("Key must not exceed 1024 characters");
  if (key.includes("\0")) throw new Error("Key must not contain null bytes");
}
function validateValue(value) {
  validateJsonValue(value, "$", /* @__PURE__ */ new WeakSet());
}
function validateJsonValue(value, path, seen) {
  if (value === void 0) {
    if (path === "$")
      throw new Error("Value must not be undefined (use null instead)");
    throw new Error(`Value must not contain undefined at ${path}`);
  }
  if (value === null) return;
  const type = typeof value;
  if (type === "string" || type === "boolean") return;
  if (type === "number") {
    if (!Number.isFinite(value))
      throw new Error(`Value must contain only finite numbers at ${path}`);
    return;
  }
  if (type === "function")
    throw new Error(
      `Value must be JSON-serializable: functions are not supported at ${path}`
    );
  if (type === "symbol")
    throw new Error(
      `Value must be JSON-serializable: symbols are not supported at ${path}`
    );
  if (type === "bigint")
    throw new Error(
      `Value must be JSON-serializable: bigints are not supported at ${path}`
    );
  if (type !== "object")
    throw new Error(`Value must be JSON-serializable at ${path}`);
  if (seen.has(value))
    throw new Error(
      `Value must be JSON-serializable: circular reference at ${path}`
    );
  seen.add(value);
  if (Array.isArray(value)) {
    for (let index = 0; index < value.length; index++) {
      if (!(index in value))
        throw new Error(`Value must not contain sparse arrays at ${path}`);
      validateJsonValue(value[index], `${path}[${index}]`, seen);
    }
    seen.delete(value);
    return;
  }
  const prototype = Object.getPrototypeOf(value);
  if (prototype !== Object.prototype && prototype !== null) {
    throw new Error(`Value must contain only plain JSON objects at ${path}`);
  }
  const symbolKeys = Object.getOwnPropertySymbols(value);
  if (symbolKeys.length > 0)
    throw new Error(`Value must not contain symbol keys at ${path}`);
  for (const [key, nestedValue] of Object.entries(value)) {
    validateJsonValue(nestedValue, `${path}.${key}`, seen);
  }
  seen.delete(value);
}

// src/domain/atomicWrite.ts
import { open, rename, unlink, writeFile } from "node:fs/promises";
import { dirname } from "node:path";
async function atomicWriteFile(filePath, buffer, useFsync) {
  const tempPath = `${filePath}.tmp.${Date.now()}.${Math.random().toString(36).substring(7)}`;
  try {
    await writeFile(tempPath, buffer);
    if (useFsync) {
      const fileHandle = await open(tempPath, "r+");
      try {
        await fileHandle.sync();
      } finally {
        await fileHandle.close();
      }
    }
    await rename(tempPath, filePath);
    if (useFsync) await syncDirectory(dirname(filePath));
  } catch (error) {
    await unlink(tempPath).catch(() => void 0);
    throw error;
  }
}
async function syncDirectory(directory) {
  try {
    const directoryHandle = await open(directory, "r");
    try {
      await directoryHandle.sync();
    } finally {
      await directoryHandle.close();
    }
  } catch {
  }
}

// src/domain/constants.ts
var TABLE_FORMAT = "pikodb.table.v1";
var EXPORT_FORMAT = "pikodb.export.v1";
var MANIFEST_FORMAT = "pikodb.manifest.v1";
var MANIFEST_FILE = ".pikodb-manifest.json";
var LOCK_FILE = ".pikodb.lock";

// src/domain/dictionaryValidation.ts
function validateDictionaryName(name) {
  if (!name || typeof name !== "string")
    throw new Error("Dictionary name must be a non-empty string");
  if (name.includes("\0"))
    throw new Error("Dictionary name must not contain null bytes");
}

// src/domain/errors.ts
function isAlreadyExistsError(error) {
  return getErrorCode(error) === "EEXIST";
}
function isNotFoundError(error) {
  return getErrorCode(error) === "ENOENT";
}
function getErrorCode(error) {
  return error && typeof error === "object" && "code" in error ? String(error.code) : void 0;
}
function formatError(error) {
  return error instanceof Error ? error.message : String(error);
}

// src/domain/json.ts
function cloneJsonValue(value) {
  if (value === null) return value;
  const type = typeof value;
  if (type === "string" || type === "boolean") return value;
  if (type === "number") {
    return Number.isFinite(value) ? value : null;
  }
  return JSON.parse(JSON.stringify(value));
}
function cloneRecord(record) {
  return {
    value: cloneJsonValue(record.value),
    version: record.version,
    timestamp: record.timestamp,
    expiration: record.expiration,
    dictionaryName: record.dictionaryName,
    dictionaryHash: record.dictionaryHash
  };
}
function jsonEquals(left, right) {
  return JSON.stringify(left) === JSON.stringify(right);
}

// src/domain/PikoTable.ts
var PikoTable = class {
  constructor(database, tableName) {
    this.database = database;
    this.tableName = tableName;
  }
  write(key, value, options, dictionaryName) {
    return this.database.write(
      this.tableName,
      key,
      value,
      options,
      dictionaryName
    );
  }
  writeMany(entries) {
    return this.database.writeMany(this.tableName, entries);
  }
  get(key) {
    return this.database.get(this.tableName, key);
  }
  getRecord(key) {
    return this.database.getRecord(this.tableName, key);
  }
  has(key) {
    return this.database.has(this.tableName, key);
  }
  update(key, updater, options) {
    return this.database.update(this.tableName, key, updater, options);
  }
  compareAndSwap(key, expectedValue, nextValue, options) {
    return this.database.compareAndSwap(
      this.tableName,
      key,
      expectedValue,
      nextValue,
      options
    );
  }
  delete(key) {
    return this.database.delete(this.tableName, key);
  }
  deleteMany(keys) {
    return this.database.deleteMany(this.tableName, keys);
  }
  size() {
    return this.database.getTableSize(this.tableName);
  }
  keys() {
    return this.database.keys(this.tableName);
  }
  values() {
    return this.database.values(this.tableName);
  }
  entries() {
    return this.database.entries(this.tableName);
  }
  cleanupExpired() {
    return this.database.cleanupExpired(this.tableName);
  }
  async *[Symbol.asyncIterator]() {
    for await (const entry of this.database.iterate(this.tableName))
      yield entry;
  }
};

// src/domain/serialization.ts
function serializeTable(table, getDictionary) {
  const records = Array.from(table.entries()).map(
    ([key, record]) => {
      const dictionary = record.dictionaryName ? getDictionary(record.dictionaryName) : void 0;
      if (dictionary && record.dictionaryHash && dictionary.hash !== record.dictionaryHash) {
        throw new Error(
          `Dictionary "${record.dictionaryName}" mapping changed for record "${key}"`
        );
      }
      const compressed = {
        d: dictionary ? transformValue(record.value, dictionary.deflate) : record.value,
        v: record.version,
        t: record.timestamp,
        x: record.expiration
      };
      if (record.dictionaryName) compressed.n = record.dictionaryName;
      if (dictionary) compressed.h = dictionary.hash;
      return [key, compressed];
    }
  );
  const serialized = {
    format: TABLE_FORMAT,
    records
  };
  return Buffer.from(JSON.stringify(serialized), "utf8");
}
function deserializeTable(buffer, tableName, getDictionary) {
  const parsed = JSON.parse(buffer.toString("utf8"));
  const data = Array.isArray(parsed) ? parsed : parsed?.records;
  if (!Array.isArray(data)) {
    throw new Error(`Table "${tableName}" has an unsupported format`);
  }
  const records = data.map(
    ([key, compressed]) => {
      validateKey(key);
      const dictionaryName = compressed.n;
      const dictionaryHash = compressed.h;
      const dictionary = dictionaryName ? getDictionary(dictionaryName) : void 0;
      if (dictionary && dictionaryHash && dictionary.hash !== dictionaryHash) {
        throw new Error(
          `Dictionary "${dictionaryName}" hash mismatch while loading table "${tableName}"`
        );
      }
      const value = dictionary ? transformValue(compressed.d, dictionary.inflate) : compressed.d;
      validateValue(value);
      return [
        key,
        {
          value,
          version: compressed.v,
          timestamp: compressed.t,
          expiration: compressed.x,
          dictionaryName: dictionaryName || void 0,
          dictionaryHash: dictionary ? dictionaryHash || dictionary.hash : void 0
        }
      ];
    }
  );
  return new Map(records);
}

// src/domain/ttl.ts
function normalizeWriteOptions(expirationOrOptions, dictionaryName) {
  if (typeof expirationOrOptions === "object" && expirationOrOptions !== null) {
    const expiration = resolveExpiration(expirationOrOptions);
    const resolvedDictionaryName = expirationOrOptions.dictionaryName;
    if (dictionaryName && resolvedDictionaryName) {
      throw new Error("Dictionary name must be provided only once");
    }
    return {
      expiration,
      dictionaryName: dictionaryName || resolvedDictionaryName,
      durable: expirationOrOptions.durable ?? false
    };
  }
  return {
    expiration: expirationOrOptions === void 0 ? null : validateExpiration(expirationOrOptions),
    dictionaryName,
    durable: false
  };
}
function validateExpiration(expiration) {
  if (!Number.isFinite(expiration))
    throw new Error("Expiration timestamp must be a finite number");
  return expiration;
}
function parseTtl(ttl) {
  if (typeof ttl === "number") {
    if (!Number.isFinite(ttl) || ttl < 0)
      throw new Error("TTL must be a non-negative finite number");
    return ttl;
  }
  const match = ttl.match(/^(\d+(?:\.\d+)?)(ms|s|m|h|d)$/);
  if (!match) {
    throw new Error(
      "TTL string must use a number followed by ms, s, m, h, or d"
    );
  }
  const amount = Number(match[1]);
  const unit = match[2];
  const multipliers = {
    ms: 1,
    s: 1e3,
    m: 60 * 1e3,
    h: 60 * 60 * 1e3,
    d: 24 * 60 * 60 * 1e3
  };
  return amount * multipliers[unit];
}
function resolveExpiration(options) {
  if (options.expirationTimestamp !== void 0 && options.ttl !== void 0) {
    throw new Error("Use either expirationTimestamp or ttl, not both");
  }
  if (options.expirationTimestamp !== void 0)
    return validateExpiration(options.expirationTimestamp);
  if (options.ttl !== void 0) return Date.now() + parseTtl(options.ttl);
  return null;
}

// src/domain/PikoDB.ts
var PikoDB = class _PikoDB {
  static states = /* @__PURE__ */ new Map();
  databaseDirectory;
  state;
  useFsync;
  commitDelay;
  started = false;
  constructor(options) {
    this.databaseDirectory = resolve(options.databaseDirectory);
    this.useFsync = options.durableWrites ?? false;
    const commitDelay = options.commitDelay ?? 0;
    if (!Number.isFinite(commitDelay) || commitDelay < 0) {
      throw new Error(
        "commitDelay must be a non-negative number of milliseconds"
      );
    }
    this.commitDelay = commitDelay;
    this.state = _PikoDB.getState(this.databaseDirectory);
    if (options.dictionaries) {
      for (const [name, dictionary] of Object.entries(options.dictionaries)) {
        this.addDictionary(name, dictionary);
      }
    }
    if (!existsSync(this.databaseDirectory))
      mkdirSync(this.databaseDirectory, { recursive: true });
  }
  /**
   * @description Initialize the database by loading existing tables from disk.
   */
  async start() {
    if (this.started) return;
    await this.acquireDirectoryLock();
    try {
      if (!this.state.loaded) {
        await this.loadExistingTables();
        this.state.loaded = true;
      }
      this.started = true;
    } catch (error) {
      await this.releaseDirectoryLock();
      if (this.state.refCount === 0)
        _PikoDB.states.delete(this.databaseDirectory);
      throw error;
    }
  }
  /**
   * @description Write a key-value pair to a table. The write resolves once
   * its data plus all earlier pending writes on the table are committed to
   * disk atomically (write-through with group commit).
   */
  async write(tableName, key, value, expirationOrOptions, dictionaryName) {
    validateTableName(tableName);
    validateKey(key);
    validateValue(value);
    const options = normalizeWriteOptions(expirationOrOptions, dictionaryName);
    await this.ensureReady();
    this.getDictionary(options.dictionaryName);
    try {
      return await this.commitMutation(tableName, options.durable, async () => {
        await this.markDirty(tableName);
        const table = await this.getOrCreateTable(tableName);
        table.set(key, this.buildNextRecord(table.get(key), value, options));
        return true;
      });
    } catch {
      return false;
    }
  }
  /**
   * @description Write multiple key-value pairs to one table in a single
   * atomic disk commit.
   */
  async writeMany(tableName, entries) {
    validateTableName(tableName);
    const prepared = Array.from(entries).map((entry) => {
      validateKey(entry.key);
      validateValue(entry.value);
      return {
        ...entry,
        options: normalizeWriteOptions(entry)
      };
    });
    if (prepared.length === 0) return true;
    await this.ensureReady();
    for (const entry of prepared)
      this.getDictionary(entry.options.dictionaryName);
    try {
      return await this.commitMutation(
        tableName,
        prepared.some((entry) => entry.options.durable),
        async () => {
          await this.markDirty(tableName);
          const table = await this.getOrCreateTable(tableName);
          const now = Date.now();
          for (const entry of prepared) {
            table.set(
              entry.key,
              this.buildNextRecord(
                table.get(entry.key),
                entry.value,
                entry.options,
                now
              )
            );
          }
          return true;
        }
      );
    } catch {
      return false;
    }
  }
  /**
   * @description Apply write/delete operations. Operations are committed in order.
   */
  async batch(operations) {
    let writes = 0;
    let deletes = 0;
    for (const operation of operations) {
      if (operation.type === "write") {
        const ok = await this.write(
          operation.tableName,
          operation.key,
          operation.value,
          operation
        );
        if (ok) writes++;
      } else if (await this.delete(operation.tableName, operation.key)) {
        deletes++;
      }
    }
    return { writes, deletes };
  }
  async get(tableName, key) {
    validateTableName(tableName);
    if (key !== void 0) validateKey(key);
    await this.ensureReady();
    return this.runTableOperation(tableName, async () => {
      const table = await this.getExistingTable(tableName);
      if (!table) return key === void 0 ? [] : void 0;
      if (key !== void 0) {
        const record = table.get(key);
        if (!record) return void 0;
        if (this.isExpired(record)) {
          await this.markDirty(tableName);
          table.delete(key);
          return void 0;
        }
        return cloneJsonValue(record.value);
      }
      const result = [];
      for (const [entryKey, record] of table.entries()) {
        if (!this.isExpired(record)) {
          result.push([entryKey, cloneJsonValue(record.value)]);
        }
      }
      await this.sweepExpired(tableName, table);
      return result;
    });
  }
  /**
   * @description Read a full record, including metadata.
   */
  async getRecord(tableName, key) {
    validateTableName(tableName);
    validateKey(key);
    await this.ensureReady();
    return this.runTableOperation(tableName, async () => {
      const table = await this.getExistingTable(tableName);
      if (!table) return void 0;
      const record = table.get(key);
      if (!record) return void 0;
      if (this.isExpired(record)) {
        await this.markDirty(tableName);
        table.delete(key);
        return void 0;
      }
      return cloneRecord(record);
    });
  }
  /**
   * @description Check whether a non-expired key exists.
   */
  async has(tableName, key) {
    return await this.getRecord(tableName, key) !== void 0;
  }
  /**
   * @description Atomically update a key from its current value.
   */
  async update(tableName, key, updater, options) {
    validateTableName(tableName);
    validateKey(key);
    await this.ensureReady();
    const normalizedOptions = normalizeWriteOptions(options);
    this.getDictionary(normalizedOptions.dictionaryName);
    try {
      return await this.commitMutation(
        tableName,
        normalizedOptions.durable,
        async () => {
          await this.markDirty(tableName);
          const table = await this.getOrCreateTable(tableName);
          const currentRecord = table.get(key);
          const currentValue = currentRecord && !this.isExpired(currentRecord) ? cloneJsonValue(currentRecord.value) : void 0;
          const nextValue = updater(currentValue);
          validateValue(nextValue);
          table.set(
            key,
            this.buildNextRecord(currentRecord, nextValue, normalizedOptions)
          );
          return true;
        }
      );
    } catch {
      return false;
    }
  }
  /**
   * @description Write a value only if the current value matches the expected value.
   */
  async compareAndSwap(tableName, key, expectedValue, nextValue, options) {
    validateTableName(tableName);
    validateKey(key);
    if (expectedValue !== void 0) validateValue(expectedValue);
    validateValue(nextValue);
    await this.ensureReady();
    const normalizedOptions = normalizeWriteOptions(options);
    this.getDictionary(normalizedOptions.dictionaryName);
    try {
      return await this.commitMutation(
        tableName,
        normalizedOptions.durable,
        async () => {
          const table = await this.getExistingTable(tableName);
          const currentRecord = table?.get(key);
          const currentValue = currentRecord && !this.isExpired(currentRecord) ? cloneJsonValue(currentRecord.value) : void 0;
          if (!jsonEquals(currentValue, expectedValue)) return false;
          await this.markDirty(tableName);
          const target = table ?? await this.getOrCreateTable(tableName);
          target.set(
            key,
            this.buildNextRecord(currentRecord, nextValue, normalizedOptions)
          );
          return true;
        }
      );
    } catch {
      return false;
    }
  }
  /**
   * @description Delete a key from a table. The delete resolves once the
   * change plus all earlier pending writes on the table are committed
   * atomically.
   */
  async delete(tableName, key) {
    validateTableName(tableName);
    validateKey(key);
    await this.ensureReady();
    try {
      return await this.commitMutation(tableName, false, async () => {
        const table = await this.getExistingTable(tableName);
        if (!table) return false;
        const record = table.get(key);
        if (!record) return false;
        await this.markDirty(tableName);
        table.delete(key);
        return !this.isExpired(record);
      });
    } catch {
      return false;
    }
  }
  /**
   * @description Delete multiple keys from one table in a single atomic commit.
   */
  async deleteMany(tableName, keys) {
    validateTableName(tableName);
    const preparedKeys = Array.from(keys);
    preparedKeys.forEach(validateKey);
    if (preparedKeys.length === 0) return 0;
    await this.ensureReady();
    try {
      return await this.commitMutation(tableName, false, async () => {
        const table = await this.getExistingTable(tableName);
        if (!table) return 0;
        const deletableKeys = [];
        for (const key of preparedKeys) {
          const record = table.get(key);
          if (record && !this.isExpired(record)) deletableKeys.push(key);
        }
        if (deletableKeys.length === 0) return 0;
        await this.markDirty(tableName);
        for (const key of deletableKeys) table.delete(key);
        return deletableKeys.length;
      });
    } catch {
      return 0;
    }
  }
  /**
   * @description Get the number of non-expired keys in a table.
   */
  async getTableSize(tableName) {
    validateTableName(tableName);
    await this.ensureReady();
    return this.runTableOperation(tableName, async () => {
      const table = await this.getExistingTable(tableName);
      if (!table) return 0;
      let size = 0;
      for (const record of table.values()) {
        if (!this.isExpired(record)) size++;
      }
      await this.sweepExpired(tableName, table);
      return size;
    });
  }
  /**
   * @description Clean up expired records from a table.
   */
  async cleanupExpired(tableName) {
    validateTableName(tableName);
    await this.ensureReady();
    try {
      return await this.commitMutation(tableName, false, async () => {
        const table = await this.getExistingTable(tableName);
        if (!table) return 0;
        return this.sweepExpired(tableName, table);
      });
    } catch {
      return 0;
    }
  }
  /**
   * @description Clean up expired records from all tables.
   */
  async cleanupAllExpired() {
    await this.ensureReady();
    const cleaned = await Promise.all(
      this.listTables().map((tableName) => this.cleanupExpired(tableName))
    );
    return cleaned.reduce((total, count) => total + count, 0);
  }
  /**
   * @description Delete an entire table and its disk file.
   */
  async deleteTable(tableName) {
    validateTableName(tableName);
    await this.ensureReady();
    try {
      return await this.runTableOperation(tableName, async () => {
        const filePath = this.tablePath(tableName);
        try {
          await unlink2(filePath);
        } catch (error) {
          if (!isNotFoundError(error)) throw error;
        }
        this.state.dirtyTables.delete(tableName);
        this.state.data.delete(tableName);
        this.state.tableNames.delete(tableName);
        await this.persistManifest();
        return true;
      });
    } catch {
      return false;
    }
  }
  /**
   * @description List all known table names.
   */
  listTables() {
    return Array.from(this.state.tableNames);
  }
  async keys(tableName) {
    validateTableName(tableName);
    await this.ensureReady();
    return this.runTableOperation(tableName, async () => {
      const table = await this.getExistingTable(tableName);
      if (!table) return [];
      const result = [];
      for (const [key, record] of table.entries()) {
        if (!this.isExpired(record)) result.push(key);
      }
      await this.sweepExpired(tableName, table);
      return result;
    });
  }
  async values(tableName) {
    return (await this.entries(tableName)).map(([, value]) => value);
  }
  async entries(tableName) {
    const entries = await this.get(tableName);
    return Array.isArray(entries) ? entries : [];
  }
  async *iterate(tableName) {
    for (const entry of await this.entries(tableName)) yield entry;
  }
  table(tableName) {
    validateTableName(tableName);
    return new PikoTable(this, tableName);
  }
  /**
   * @description Force persistence of all pending changes to disk.
   */
  async flush() {
    await this.ensureReady();
    this.cancelDeferredFlush();
    const dirtyTables = Array.from(this.state.dirtyTables.keys());
    await Promise.all(
      dirtyTables.map((tableName) => this.enqueueFlush(tableName))
    );
  }
  /**
   * @description Close the database by flushing all data to disk.
   */
  async close() {
    if (!this.started) return;
    await this.flush();
    this.started = false;
    await this.releaseDirectoryLock();
  }
  /**
   * @description Add a dictionary for compression.
   */
  addDictionary(name, dictionary) {
    validateDictionaryName(name);
    const processed = processDictionary(dictionary);
    const existing = this.state.dictionaries.get(name);
    if (existing && existing.hash !== processed.hash) {
      throw new Error(
        `Dictionary "${name}" already exists with a different mapping. Use a new dictionary name to avoid corrupting existing records.`
      );
    }
    this.state.dictionaries.set(name, processed);
  }
  /**
   * @description Remove a dictionary by name if no loaded record uses it.
   */
  removeDictionary(name) {
    validateDictionaryName(name);
    for (const table of this.state.data.values()) {
      for (const record of table.values()) {
        if (record.dictionaryName === name) {
          throw new Error(
            `Dictionary "${name}" cannot be removed while records still reference it`
          );
        }
      }
    }
    return this.state.dictionaries.delete(name);
  }
  /**
   * @description List all available dictionary names.
   */
  listDictionaries() {
    return Array.from(this.state.dictionaries.keys());
  }
  async exportData() {
    await this.ensureReady();
    await this.cleanupAllExpired();
    const tableNames = this.listTables();
    const exported = await Promise.all(
      tableNames.map(
        async (tableName) => this.runTableOperation(tableName, async () => {
          const table = await this.getExistingTable(tableName);
          return table ? Array.from(table.entries()).map(([key, record]) => [
            key,
            cloneRecord(record)
          ]) : [];
        })
      )
    );
    const tables = {};
    tableNames.forEach((tableName, index) => {
      tables[tableName] = exported[index];
    });
    return {
      format: EXPORT_FORMAT,
      exportedAt: (/* @__PURE__ */ new Date()).toISOString(),
      tables
    };
  }
  async importData(data, options = {}) {
    if (data.format !== EXPORT_FORMAT)
      throw new Error("Unsupported PikoDB export format");
    await this.ensureReady();
    for (const [tableName, records] of Object.entries(data.tables)) {
      validateTableName(tableName);
      await this.commitMutation(tableName, false, async () => {
        const existing = await this.getExistingTable(tableName);
        if (!options.overwrite && existing && existing.size > 0) {
          throw new Error(
            `Table "${tableName}" already exists. Pass overwrite: true to replace it.`
          );
        }
        const nextTable = /* @__PURE__ */ new Map();
        for (const [key, record] of records) {
          validateKey(key);
          validateValue(record.value);
          if (record.dictionaryName) {
            const dictionary = this.getDictionary(record.dictionaryName);
            if (record.dictionaryHash && record.dictionaryHash !== dictionary.hash)
              throw new Error(
                `Dictionary "${record.dictionaryName}" hash does not match imported record "${key}"`
              );
          }
          nextTable.set(key, cloneRecord(record));
        }
        await this.markDirty(tableName);
        const table = await this.getOrCreateTable(tableName);
        table.clear();
        for (const [key, record] of nextTable) table.set(key, record);
        return true;
      });
    }
  }
  async stats() {
    await this.ensureReady();
    const sizes = await Promise.all(
      this.listTables().map((tableName) => this.getTableSize(tableName))
    );
    return {
      tables: this.listTables().length,
      records: sizes.reduce((total, size) => total + size, 0),
      dictionaries: this.state.dictionaries.size
    };
  }
  static getState(databaseDirectory) {
    let state = _PikoDB.states.get(databaseDirectory);
    if (!state) {
      state = {
        data: /* @__PURE__ */ new Map(),
        tableNames: /* @__PURE__ */ new Set(),
        tableQueues: /* @__PURE__ */ new Map(),
        dictionaries: /* @__PURE__ */ new Map(),
        refCount: 0,
        loaded: false,
        dirtyTables: /* @__PURE__ */ new Map(),
        flushJobs: /* @__PURE__ */ new Map(),
        persistedTableNames: /* @__PURE__ */ new Set(),
        ticketSeq: 0,
        flushTimer: void 0
      };
      _PikoDB.states.set(databaseDirectory, state);
    }
    return state;
  }
  async ensureReady() {
    if (!this.started) await this.start();
  }
  async acquireDirectoryLock() {
    if (this.state.refCount > 0) {
      this.state.refCount++;
      return;
    }
    this.state.lockHandle = await this.openLockFile();
    this.state.refCount = 1;
  }
  async releaseDirectoryLock() {
    if (this.state.refCount === 0) return;
    this.state.refCount--;
    if (this.state.refCount > 0) return;
    const lockHandle = this.state.lockHandle;
    this.state.lockHandle = void 0;
    if (lockHandle) await lockHandle.close();
    try {
      await unlink2(this.lockPath());
    } catch (error) {
      if (!isNotFoundError(error)) throw error;
    }
    this.state.loaded = false;
    _PikoDB.states.delete(this.databaseDirectory);
  }
  async openLockFile() {
    const lockPath = this.lockPath();
    try {
      const handle = await open2(lockPath, "wx");
      await handle.writeFile(
        JSON.stringify({
          pid: process.pid,
          createdAt: (/* @__PURE__ */ new Date()).toISOString()
        })
      );
      await handle.sync().catch(() => void 0);
      return handle;
    } catch (error) {
      if (!isAlreadyExistsError(error)) throw error;
      const stale = await this.isStaleLock();
      if (stale) {
        await unlink2(lockPath).catch(() => void 0);
        return this.openLockFile();
      }
      throw new Error(
        `PikoDB database directory is already open: ${this.databaseDirectory}`
      );
    }
  }
  async isStaleLock() {
    try {
      const content = await readFile(this.lockPath(), "utf8");
      const parsed = JSON.parse(content);
      const pid = parsed?.pid;
      if (typeof pid !== "number" || pid <= 0) return true;
      if (pid === process.pid) return false;
      try {
        process.kill(pid, 0);
        return false;
      } catch (error) {
        const code = getErrorCode(error);
        return code === "ESRCH";
      }
    } catch {
      return false;
    }
  }
  async loadExistingTables() {
    const manifest = await this.readManifest();
    this.state.data.clear();
    this.state.tableNames.clear();
    if (manifest) {
      for (const tableName of manifest.tables) {
        validateTableName(tableName);
        this.state.tableNames.add(tableName);
        await this.loadTable(tableName, true);
      }
      this.state.persistedTableNames = new Set(manifest.tables);
      return;
    }
    const entries = readdirSync(this.databaseDirectory, {
      withFileTypes: true
    });
    for (const entry of entries) {
      if (!entry.isFile()) continue;
      if (this.shouldSkipDirectoryEntry(entry.name)) continue;
      const loaded = await this.loadTable(entry.name, false);
      if (loaded) this.state.tableNames.add(entry.name);
    }
    await this.persistManifest();
  }
  async readManifest() {
    if (!existsSync(this.manifestPath())) return void 0;
    const parsed = JSON.parse(await readFile(this.manifestPath(), "utf8"));
    if (parsed?.format !== MANIFEST_FORMAT || !Array.isArray(parsed.tables))
      throw new Error("Invalid PikoDB manifest");
    return {
      format: MANIFEST_FORMAT,
      tables: parsed.tables
    };
  }
  shouldSkipDirectoryEntry(file) {
    return file.startsWith(".") || file.includes(".tmp.") || file.includes(".corrupt.");
  }
  async getExistingTable(tableName) {
    const loadedTable = this.state.data.get(tableName);
    if (loadedTable) return loadedTable;
    if (!this.state.tableNames.has(tableName)) return void 0;
    const loaded = await this.loadTable(tableName, true);
    return loaded ? this.state.data.get(tableName) : void 0;
  }
  async getOrCreateTable(tableName) {
    const dirtyEntry = this.state.dirtyTables.get(tableName);
    if (!dirtyEntry || dirtyEntry.before !== void 0) {
      const existing = await this.getExistingTable(tableName);
      if (existing) return existing;
    }
    const inMemory = this.state.data.get(tableName);
    if (inMemory) return inMemory;
    const table = /* @__PURE__ */ new Map();
    this.state.data.set(tableName, table);
    return table;
  }
  /**
   * Runs a mutating operation for one table and, in write-through mode
   * (the default), resolves only after a disk commit covering the mutation
   * has completed. Concurrent mutations on the same table are coalesced into
   * a single atomic commit, so each `write` call costs one in-memory update
   * plus its amortized share of one serialize + one atomic file write.
   */
  async commitMutation(tableName, durable, mutate) {
    const ticket = this.state.ticketSeq++;
    const result = await this.runTableOperation(tableName, async () => {
      const value = await mutate();
      if (this.commitDelay > 0 && durable) {
        if (this.state.dirtyTables.has(tableName))
          await this.flushTable(tableName);
      }
      return value;
    });
    if (this.commitDelay === 0) {
      await this.awaitCoveringFlush(tableName, ticket);
    }
    return result;
  }
  /**
   * Marks a table as having pending uncommitted mutations. Takes a rollback
   * snapshot (shallow copy of the live records) when this is the first
   * mutation of the current flush batch, loading the table first if it is
   * only lazily present. Tables that did not exist are registered here.
   *
   * In deferred mode this also (re)arms the debounce timer, so cleanup
   * sweeps triggered by reads are eventually flushed even if no further
   * write arrives.
   */
  async markDirty(tableName) {
    if (!this.state.dirtyTables.has(tableName)) {
      if (this.state.tableNames.has(tableName) && !this.state.data.has(tableName)) {
        await this.loadTable(tableName, true);
      }
      const existing = this.state.data.get(tableName);
      if (!existing && !this.state.tableNames.has(tableName)) {
        this.state.dirtyTables.set(tableName, { before: void 0 });
        this.state.tableNames.add(tableName);
      } else {
        this.state.dirtyTables.set(tableName, {
          before: new Map(existing ?? [])
        });
      }
    }
    if (this.commitDelay > 0) this.scheduleDeferredFlush();
  }
  /**
   * Lazily removes expired records from an in-memory table and marks it
   * dirty so the next coalesced flush persists the cleanup. Returns the
   * number of records swept.
   */
  async sweepExpired(tableName, table) {
    const expiredKeys = [];
    for (const [key, record] of table.entries()) {
      if (this.isExpired(record)) expiredKeys.push(key);
    }
    if (expiredKeys.length === 0) return 0;
    await this.markDirty(tableName);
    for (const key of expiredKeys) table.delete(key);
    return expiredKeys.length;
  }
  /**
   * Builds the next record for a key write, bumping the version and keeping
   * the dictionary hash consistent with the active dictionary.
   */
  buildNextRecord(currentRecord, value, options, timestamp = Date.now()) {
    const dictionary = this.getDictionary(options.dictionaryName);
    return {
      value: cloneJsonValue(value),
      version: (currentRecord?.version || 0) + 1,
      timestamp,
      expiration: options.expiration,
      dictionaryName: options.dictionaryName,
      dictionaryHash: dictionary?.hash
    };
  }
  /**
   * Waits for the flush that will contain this operation's mutation. A flush
   * job covers every mutation enqueued before it, so any flush whose ticket
   * is greater than ours includes our change; if none exists yet we enqueue
   * one at the tail of the table's queue, which covers us and any mutations
   * already queued ahead of it.
   */
  async awaitCoveringFlush(tableName, ticket) {
    const existing = this.state.flushJobs.get(tableName);
    if (existing && existing.ticket > ticket) {
      await existing.promise;
      return;
    }
    if (!this.state.dirtyTables.has(tableName)) return;
    await this.enqueueFlush(tableName, ticket);
  }
  enqueueFlush(tableName, afterTicket) {
    const existing = this.state.flushJobs.get(tableName);
    if (existing && (afterTicket === void 0 || existing.ticket > afterTicket)) {
      return existing.promise;
    }
    const ticket = this.state.ticketSeq++;
    const promise = this.runTableOperation(
      tableName,
      () => this.flushTable(tableName)
    ).finally(() => {
      const job = this.state.flushJobs.get(tableName);
      if (job && job.ticket === ticket) this.state.flushJobs.delete(tableName);
    });
    promise.catch(() => void 0);
    this.state.flushJobs.set(tableName, { promise, ticket });
    return promise;
  }
  /**
   * Commits one coalesced batch: serializes the table once, performs one
   * atomic write (and a manifest write only when the table name set changed),
   * and clears the dirty flag. On failure, memory (and, best effort, the
   * table file) is rolled back to the start of the batch and the failure is
   * propagated to the awaiting operations.
   */
  async flushTable(tableName) {
    const entry = this.state.dirtyTables.get(tableName);
    if (!entry) return;
    const table = this.state.data.get(tableName);
    if (!table) {
      this.state.dirtyTables.delete(tableName);
      return;
    }
    try {
      const buffer = serializeTable(table, (name) => this.getDictionary(name));
      await atomicWriteFile(this.tablePath(tableName), buffer, this.useFsync);
      this.state.dirtyTables.delete(tableName);
      if (this.manifestNeedsWrite()) await this.persistManifest();
    } catch (error) {
      await this.revertTable(tableName, entry);
      throw error;
    }
  }
  /**
   * Restores the pre-batch state after a failed commit: memory goes back to
   * the rollback snapshot, batch-created tables disappear entirely, and the
   * table file is rewritten (or removed) so a crash immediately after a
   * failed write cannot resurrect the rejected batch.
   */
  async revertTable(tableName, entry) {
    this.state.dirtyTables.delete(tableName);
    if (entry.before === void 0) {
      this.state.data.delete(tableName);
      this.state.tableNames.delete(tableName);
      await unlink2(this.tablePath(tableName)).catch(() => void 0);
      return;
    }
    this.state.data.set(tableName, entry.before);
    this.state.tableNames.add(tableName);
    try {
      const buffer = serializeTable(
        entry.before,
        (name) => this.getDictionary(name)
      );
      await atomicWriteFile(this.tablePath(tableName), buffer, this.useFsync);
    } catch {
    }
  }
  scheduleDeferredFlush() {
    if (this.state.flushTimer) return;
    const timer = setTimeout(() => {
      this.state.flushTimer = void 0;
      void this.flushDirtyTables().catch(() => void 0);
    }, this.commitDelay);
    if (typeof timer.unref === "function") timer.unref();
    this.state.flushTimer = timer;
  }
  cancelDeferredFlush() {
    const timer = this.state.flushTimer;
    if (!timer) return;
    clearTimeout(timer);
    this.state.flushTimer = void 0;
  }
  async flushDirtyTables() {
    const dirtyTables = Array.from(this.state.dirtyTables.keys());
    await Promise.all(
      dirtyTables.map((tableName) => this.enqueueFlush(tableName))
    );
  }
  manifestNeedsWrite() {
    if (this.state.tableNames.size !== this.state.persistedTableNames.size)
      return true;
    for (const tableName of this.state.tableNames) {
      if (!this.state.persistedTableNames.has(tableName)) return true;
    }
    return false;
  }
  async loadTable(tableName, knownTable) {
    const filePath = this.tablePath(tableName);
    if (!existsSync(filePath)) {
      if (knownTable) throw new Error(`Table file is missing: ${tableName}`);
      return false;
    }
    try {
      const buffer = await readFile(filePath);
      if (buffer.length === 0) {
        this.state.data.set(tableName, /* @__PURE__ */ new Map());
        return true;
      }
      const tableData = deserializeTable(
        buffer,
        tableName,
        (name) => this.getDictionary(name)
      );
      this.state.data.set(tableName, tableData);
      return true;
    } catch (error) {
      if (!knownTable) return false;
      const corruptPath = `${filePath}.corrupt.${Date.now()}`;
      await rename2(filePath, corruptPath).catch(() => void 0);
      throw new Error(
        `Failed to load table "${tableName}". Corrupt file moved to "${corruptPath}": ${formatError(error)}`
      );
    }
  }
  async persistManifest() {
    const manifest = {
      format: MANIFEST_FORMAT,
      tables: Array.from(this.state.tableNames).sort()
    };
    await atomicWriteFile(
      this.manifestPath(),
      Buffer.from(JSON.stringify(manifest), "utf8"),
      this.useFsync
    );
    this.state.persistedTableNames = new Set(this.state.tableNames);
  }
  runTableOperation(tableName, operation) {
    const previous = this.state.tableQueues.get(tableName) ?? Promise.resolve();
    let release;
    const current = new Promise((resolveRelease) => {
      release = resolveRelease;
    });
    const queued = previous.catch(() => void 0).then(() => current);
    this.state.tableQueues.set(tableName, queued);
    return previous.catch(() => void 0).then(operation).finally(() => {
      this.finishTableOperation(tableName, queued, release);
    });
  }
  /**
   * Releases one operation's hold on the table queue. When the queue goes
   * idle, write-through mode commits anything left dirty (pending mutations
   * or lazy expiry cleanups) in one coalesced atomic write.
   */
  finishTableOperation(tableName, queued, release) {
    release();
    if (this.state.tableQueues.get(tableName) !== queued) return;
    this.state.tableQueues.delete(tableName);
    if (this.commitDelay === 0 && this.state.dirtyTables.has(tableName)) {
      void this.enqueueFlush(tableName);
    }
  }
  isExpired(record) {
    if (record.expiration === null) return false;
    return Date.now() >= record.expiration;
  }
  getDictionary(name) {
    if (!name) return void 0;
    const dictionary = this.state.dictionaries.get(name);
    if (!dictionary) {
      throw new Error(
        `Dictionary "${name}" not found. Available dictionaries: ${Array.from(this.state.dictionaries.keys()).join(", ") || "none"}`
      );
    }
    return dictionary;
  }
  tablePath(tableName) {
    return join(this.databaseDirectory, tableName);
  }
  manifestPath() {
    return join(this.databaseDirectory, MANIFEST_FILE);
  }
  lockPath() {
    return join(this.databaseDirectory, LOCK_FILE);
  }
};
export {
  PikoDB,
  PikoTable,
  processDictionary,
  transformValue
};
