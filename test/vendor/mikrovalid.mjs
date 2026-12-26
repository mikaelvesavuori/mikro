// ../mikrovalid/src/domain/MikroValid.ts
var RE_ALPHANUMERIC = /^[a-zA-Z0-9]+$/;
var RE_NUMERIC = /^-?\d+(\.\d+)?$/;
var RE_EMAIL = /^[a-zA-Z0-9._-]+@[a-zA-Z0-9.-]+\.[a-zA-Z]{2,4}$/;
var RE_DATE = /^\d{4}-\d{2}-\d{2}$/;
var RE_URL = /^(https?):\/\/[^\s$.?#].[^\s]*$/;
var RE_HEXCOLOR = /^#?([a-f0-9]{6}|[a-f0-9]{3})$/i;
var EMPTY_MAP = /* @__PURE__ */ new Map();
var EMPTY_ERRORS = Object.freeze([]);
var ROOT_RESERVED_KEYS = /* @__PURE__ */ new Set(["required", "additionalProperties"]);
var NODE_RESERVED_KEYS = /* @__PURE__ */ new Set(["type", "required", "additionalProperties"]);
function isPlainObject(input) {
  return input !== null && typeof input === "object" && !Array.isArray(input) && Object.getPrototypeOf(input) === Object.prototype;
}
function compilePropValidator(propSchema) {
  const type = propSchema.type;
  const format = typeof propSchema.format === "string" ? propSchema.format : null;
  const minLength = typeof propSchema.minLength === "number" ? propSchema.minLength : null;
  const maxLength = typeof propSchema.maxLength === "number" ? propSchema.maxLength : null;
  const minValue = typeof propSchema.minValue === "number" ? propSchema.minValue : null;
  const maxValue = typeof propSchema.maxValue === "number" ? propSchema.maxValue : null;
  const matchesPattern = propSchema.matchesPattern instanceof RegExp ? propSchema.matchesPattern : null;
  let typeChecker = null;
  if (type) {
    const types = Array.isArray(type) ? type : [type];
    const checkers = types.map((t) => {
      switch (t) {
        case "string":
          return (input) => typeof input === "string";
        case "number":
          return (input) => typeof input === "number" && !Number.isNaN(input);
        case "boolean":
          return (input) => typeof input === "boolean";
        case "object":
          return (input) => isPlainObject(input);
        case "array":
          return (input) => Array.isArray(input);
        default:
          return () => false;
      }
    });
    typeChecker = (input) => checkers.some((c) => c(input));
  }
  let formatChecker = null;
  if (format) {
    switch (format) {
      case "alphanumeric":
        formatChecker = (input) => RE_ALPHANUMERIC.test(input);
        break;
      case "numeric":
        formatChecker = (input) => RE_NUMERIC.test(input);
        break;
      case "email":
        formatChecker = (input) => RE_EMAIL.test(input);
        break;
      case "date":
        formatChecker = (input) => RE_DATE.test(input);
        break;
      case "url":
        formatChecker = (input) => RE_URL.test(input);
        break;
      case "hexColor":
        formatChecker = (input) => RE_HEXCOLOR.test(input);
        break;
    }
  }
  return (path, value, results) => {
    if (typeChecker && !typeChecker(value))
      results.push({ key: path, value, success: false, error: "Invalid type" });
    if (formatChecker && !formatChecker(value))
      results.push({ key: path, value, success: false, error: "Invalid format" });
    if (minLength && !isMinLen(minLength, value))
      results.push({ key: path, value, success: false, error: "Length too short" });
    if (maxLength && !isMaxLen(maxLength, value))
      results.push({ key: path, value, success: false, error: "Length too long" });
    if (minValue && !isMinVal(minValue, value))
      results.push({ key: path, value, success: false, error: "Value too small" });
    if (maxValue && !isMaxVal(maxValue, value))
      results.push({ key: path, value, success: false, error: "Value too large" });
    if (matchesPattern && !matchesPattern.test(value))
      results.push({ key: path, value, success: false, error: "Pattern does not match" });
  };
}
function isMinLen(minLength, input) {
  if (Array.isArray(input)) return input.length >= minLength;
  return input?.toString().length >= minLength;
}
function isMaxLen(maxLength, input) {
  if (Array.isArray(input)) return input.length <= maxLength;
  return input?.toString().length <= maxLength;
}
function isMinVal(minValue, input) {
  return input >= minValue;
}
function isMaxVal(maxValue, input) {
  return input <= maxValue;
}
function checkType(expected, input) {
  if (!Array.isArray(expected)) expected = [expected];
  return expected.some((type) => {
    switch (type) {
      case "string":
        return typeof input === "string";
      case "number":
        return typeof input === "number" && !Number.isNaN(input);
      case "boolean":
        return typeof input === "boolean";
      case "object":
        return isPlainObject(input);
      case "array":
        return Array.isArray(input);
      default:
        return false;
    }
  });
}
function checkFormat(expected, input) {
  switch (expected) {
    case "alphanumeric":
      return RE_ALPHANUMERIC.test(input);
    case "numeric":
      return RE_NUMERIC.test(input);
    case "email":
      return RE_EMAIL.test(input);
    case "date":
      return RE_DATE.test(input);
    case "url":
      return RE_URL.test(input);
    case "hexColor":
      return RE_HEXCOLOR.test(input);
  }
}
var MikroValid = class {
  /**
   * Toggle to silence (suppress) non-critical messages, such as warnings.
   */
  isSilent;
  propertyPath = "";
  metaCache = /* @__PURE__ */ new WeakMap();
  constructor(isSilent = false) {
    this.isSilent = isSilent;
  }
  getMeta(schema) {
    let meta = this.metaCache.get(schema);
    if (meta) return meta;
    const schemaKeys = Object.keys(schema);
    const propKeys = [];
    for (const key of schemaKeys) {
      if (key !== "required" && key !== "additionalProperties") propKeys.push(key);
    }
    const propValidators = [];
    const propMetas = [];
    const propItems = [];
    const propItemsValidators = [];
    const propSchemas = [];
    const propValidatorMap = /* @__PURE__ */ new Map();
    for (const key of propKeys) {
      const propSchema = schema[key];
      const isObj = typeof propSchema === "object" && propSchema !== null;
      const validator = compilePropValidator(propSchema);
      propValidators.push(validator);
      propValidatorMap.set(key, validator);
      propMetas.push(isObj ? this.getMeta(propSchema) : null);
      const items = propSchema?.items ?? null;
      propItems.push(items);
      propItemsValidators.push(items ? compilePropValidator(items) : null);
      propSchemas.push(propSchema);
    }
    meta = {
      propKeys,
      requiredSet: new Set(schema.required || []),
      requiredKeys: schema.required || [],
      hasRequired: (schema.required || []).length > 0,
      additionalProperties: schema.additionalProperties ?? true,
      schemaKeys,
      schemaKeySet: new Set(schemaKeys),
      propValidators,
      propMetas,
      propItems,
      propItemsValidators,
      propSchemas,
      propValidatorMap
    };
    this.metaCache.set(schema, meta);
    return meta;
  }
  /**
   * @description MikroValid is a lightweight validator
   * that works both on the client and server.
   *
   * Provide a JSON object schema and your input and MikroValid
   * takes care of the rest.
   *
   * @example
   * import { MikroValid } from 'mikrovalid';
   *
   * const mikrovalid = new MikroValid();
   *
   * const schema = {
   *   properties: {
   *     personal: {
   *       name: { type: 'string' },
   *       required: ['name']
   *     },
   *     work: {
   *       office: { type: 'string' },
   *       currency: { type: 'string' },
   *       salary: { type: 'number' },
   *       required: ['office']
   *     },
   *     required: ['personal', 'work']
   *   }
   * };
   *
   * const input = {
   *   personal: {
   *     name: 'Sam Person'
   *   },
   *   work: {
   *     office: 'London',
   *     currency: 'GBP',
   *     salary: 10000
   *   }
   * };
   *
   * const { success, errors } = mikrovalid.test(schema, input);
   *
   * console.log('Was the test successful?', success);
   */
  test(schema, input) {
    if (!input) throw new Error("Missing input!");
    this.updatePropertyPath();
    const { results, errors } = this.validate(schema.properties, input);
    if (errors.length === 0) {
      const failed = [];
      for (let i = 0; i < results.length; i++) {
        if (!results[i].success) failed.push(results[i]);
      }
      if (failed.length === 0) return { errors: EMPTY_ERRORS, success: true };
      return { errors: failed, success: false };
    }
    const aggregatedErrors = this.compileErrors(results, errors);
    return {
      errors: aggregatedErrors,
      success: aggregatedErrors.length === 0
    };
  }
  /**
   * @description Aggregate errors into a flat array.
   */
  compileErrors(results, errors) {
    const resultErrors = results.filter((result) => result.success === false);
    return errors.concat(resultErrors);
  }
  /**
   * @description This is the main recursive loop that checks
   * all fields/properties and any nested objects.
   */
  validate(schema, input, results = [], errors = []) {
    const meta = this.getMeta(schema);
    if (meta.hasRequired) {
      errors = this.checkForRequiredKeysErrors(meta.requiredKeys, input, errors);
    }
    if (!meta.additionalProperties) {
      errors = this.checkForDisallowedProperties(
        Object.keys(input),
        meta.schemaKeySet,
        errors,
        false
      );
    }
    const propKeys = meta.propKeys;
    const len = propKeys.length;
    for (let i = 0; i < len; i++) {
      const key = propKeys[i];
      const inputKey = input[key];
      if (meta.requiredSet.has(key)) {
        const innerMeta = meta.propMetas[i];
        if (innerMeta?.hasRequired) {
          errors = this.checkForRequiredKeysErrors(
            innerMeta.requiredKeys,
            inputKey,
            errors
          );
        }
      }
      if (this.isDefined(inputKey)) {
        const innerMeta = meta.propMetas[i];
        this.handleValidationCompiled(
          key,
          inputKey,
          meta.propSchemas[i],
          meta.propValidators[i],
          meta.propItems[i],
          meta.propItemsValidators[i],
          innerMeta ? innerMeta.propValidatorMap : EMPTY_MAP,
          results,
          errors
        );
        if (innerMeta && !innerMeta.additionalProperties && isPlainObject(inputKey)) {
          errors = this.checkForDisallowedProperties(
            Object.keys(inputKey),
            innerMeta.schemaKeySet,
            errors,
            false
          );
        }
      }
    }
    return { results, errors };
  }
  /**
   * @description Updates the internal `propertyPath` value. This is used
   * when outputting the full path to the key where any errors are found.
   */
  updatePropertyPath(key, startValue = "") {
    if (!key) {
      this.propertyPath = "";
      return;
    }
    if (startValue) {
      this.propertyPath = `${startValue}.${key}`;
    } else if (this.propertyPath) {
      this.propertyPath = `${this.propertyPath}.${key}`;
    } else {
      this.propertyPath = key;
    }
  }
  /**
   * @description Checks if a value is actually defined as a non-null value.
   */
  isDefined(value) {
    if (value === 0 && typeof value === "number") return true;
    if (value === "" || typeof value === "boolean") return true;
    return !!value;
  }
  /**
   * @description Checks if there are required keys and adds errors if needed.
   */
  checkForRequiredKeysErrors(schema, input, errors) {
    if (!this.areRequiredKeysPresent(schema, input)) {
      const inputKeys = input ? Object.keys(input) : [];
      const missingKeys = this.findNonOverlappingElements(schema, inputKeys);
      const message = missingKeys.length > 0 ? `Missing the required key: '${missingKeys.join(", ")}'!` : `Missing values for required keys: '${inputKeys.filter((key) => !input[key]).join(", ")}'!`;
      errors.push({
        key: "",
        value: input,
        success: false,
        error: message
      });
    }
    return errors;
  }
  /**
   * @description Checks if there are disallowed properties and adds errors if needed.
   */
  checkForDisallowedProperties(inputKeys, propertyKeys, errors, isAdditionalsOk) {
    if (!isAdditionalsOk) {
      const additionals = inputKeys.filter((value) => !propertyKeys.has(value));
      if (additionals.length > 0)
        errors.push({
          key: `${propertyKeys}`,
          value: inputKeys,
          success: false,
          error: `Has additional (disallowed) properties: '${additionals.join(", ")}'!`
        });
    }
    return errors;
  }
  /**
   * @description Runs validation in the right way, based on whether the
   * input is an object or not. Uses pre-compiled validators.
   */
  handleValidationCompiled(key, inputKey, propertyKey, validator, itemsSchema, itemsValidator, validatorMap, results, errors) {
    this.updatePropertyPath(key);
    validator(this.propertyPath, inputKey, results);
    if (Array.isArray(inputKey) && itemsSchema != null && itemsValidator) {
      for (const arrayItem of inputKey) {
        itemsValidator(this.propertyPath, arrayItem, results);
      }
      this.updatePropertyPath();
    } else if (isPlainObject(inputKey)) {
      const objInput = inputKey;
      const keys = Object.keys(objInput);
      const currentPath = this.propertyPath;
      for (const innerKey of keys) {
        this.updatePropertyPath(innerKey, currentPath);
        const innerValue = objInput[innerKey];
        const innerSchema = propertyKey[innerKey];
        if (Array.isArray(innerValue) && innerSchema?.items != null) {
          const itemsSchema2 = innerSchema.items;
          for (const arrayItem of innerValue) {
            this.pushValidationErrors(
              this.propertyPath,
              itemsSchema2,
              arrayItem,
              results
            );
          }
          this.updatePropertyPath();
        } else {
          const innerValidator = validatorMap.get(innerKey);
          if (innerValidator) {
            innerValidator(this.propertyPath, innerValue, results);
          } else {
            this.pushValidationErrors(this.propertyPath, innerSchema, innerValue, results);
          }
        }
        if (isPlainObject(innerSchema) && isPlainObject(innerValue)) {
          this.validate(innerSchema, innerValue, results, errors);
        }
      }
    } else {
      this.updatePropertyPath();
    }
  }
  /**
   * @description Return a list of all unique, non-overlapping elements from an array.
   */
  findNonOverlappingElements(target, truth) {
    const truthSet = new Set(truth);
    return target.filter((value) => !truthSet.has(value));
  }
  /**
   * @description Checks if all required keys are present in the input object and that they have a defined value.
   */
  areRequiredKeysPresent(requiredKeys, input = {}) {
    if (requiredKeys.length === 0) return true;
    for (const key of requiredKeys) {
      if (!(key in input) || !this.isDefined(input[key])) return false;
    }
    return true;
  }
  /**
   * @description Validates a single property and pushes any errors directly into the results array.
   */
  pushValidationErrors(key, properties, value, results) {
    if (!properties) {
      if (!this.isSilent)
        console.warn(`Missing property '${properties}' for match '${value}'. Skipping...`);
      results.push({ key, value, success: true, error: "" });
      return;
    }
    const props = properties;
    const type = props.type;
    const format = typeof props.format === "string" ? props.format : null;
    const minLength = typeof props.minLength === "number" ? props.minLength : null;
    const maxLength = typeof props.maxLength === "number" ? props.maxLength : null;
    const minValue = typeof props.minValue === "number" ? props.minValue : null;
    const maxValue = typeof props.maxValue === "number" ? props.maxValue : null;
    const matchesPattern = props.matchesPattern instanceof RegExp ? props.matchesPattern : void 0;
    if (type && !checkType(type, value))
      results.push({ key, value, success: false, error: "Invalid type" });
    if (format && !checkFormat(format, value))
      results.push({ key, value, success: false, error: "Invalid format" });
    if (minLength && !isMinLen(minLength, value))
      results.push({ key, value, success: false, error: "Length too short" });
    if (maxLength && !isMaxLen(maxLength, value))
      results.push({ key, value, success: false, error: "Length too long" });
    if (minValue && !isMinVal(minValue, value))
      results.push({ key, value, success: false, error: "Value too small" });
    if (maxValue && !isMaxVal(maxValue, value))
      results.push({ key, value, success: false, error: "Value too large" });
    if (matchesPattern && !matchesPattern.test(value))
      results.push({ key, value, success: false, error: "Pattern does not match" });
  }
  /**
   * @description Generates a functional validation schema from the provided input.
   *
   * @example
   * import { MikroValid } from 'mikrovalid';
   *
   * const mikrovalid = new MikroValid();
   *
   * const input = {
   *   personal: {
   *     name: 'Sam Person'
   *   },
   *   work: {
   *     office: 'London',
   *     currency: 'GBP',
   *     salary: 10000
   *   }
   * };
   *
   * mikrovalid.schemaFrom(input);
   */
  schemaFrom(input) {
    const schema = {
      properties: {
        additionalProperties: false,
        required: []
      }
    };
    const properties = schema.properties;
    for (const key in input) {
      const value = input[key];
      properties.required.push(key);
      if (ROOT_RESERVED_KEYS.has(key)) {
        this.warnSkippedProperty(key);
        continue;
      }
      if (Array.isArray(value)) properties[key] = this.generateArraySchema(value);
      else if (typeof value === "object" && value !== null)
        properties[key] = this.generateNestedObjectSchema(value);
      else properties[key] = this.generatePropertySchema(value);
    }
    return schema;
  }
  generateArraySchema(array) {
    const schema = { type: "array" };
    const cleanedArray = array.filter((element) => element != null);
    if (cleanedArray.length > 0) {
      const firstElement = cleanedArray[0];
      const allOfSameType = cleanedArray.every((element) => typeof element === typeof firstElement);
      if (allOfSameType) {
        if (Array.isArray(firstElement)) {
          schema.items = this.generateArraySchema(firstElement);
        } else if (typeof firstElement === "object") {
          schema.items = this.generateNestedObjectSchema(firstElement);
        } else {
          const items = this.generatePropertySchema(firstElement);
          if (items.type === "string" && cleanedArray.some((element) => element === ""))
            delete items.minLength;
          schema.items = items;
        }
      } else if (!this.isSilent) {
        console.warn(
          "All elements in array are not of the same type. Unable to generate a schema for these elements."
        );
      }
    }
    return schema;
  }
  generateNestedObjectSchema(input) {
    const schema = {
      type: "object",
      additionalProperties: false,
      required: []
    };
    for (const key in input) {
      const value = input[key];
      schema.required.push(key);
      if (NODE_RESERVED_KEYS.has(key)) {
        this.warnSkippedProperty(key);
        continue;
      }
      if (Array.isArray(value)) schema[key] = this.generateArraySchema(value);
      else if (typeof value === "object" && value !== null)
        schema[key] = this.generateNestedObjectSchema(value);
      else schema[key] = this.generatePropertySchema(value);
    }
    return schema;
  }
  generatePropertySchema(value) {
    const type = typeof value;
    const schema = { type };
    switch (type) {
      case "string":
        if (value !== "") schema.minLength = 1;
        break;
    }
    return schema;
  }
  /**
   * @description The flat schema format only holds one value per key, so
   * input properties that collide with reserved schema keywords keep their
   * metadata meaning and cannot be type-constrained in generated schemas.
   */
  warnSkippedProperty(key) {
    if (!this.isSilent)
      console.warn(
        `Property '${key}' collides with a reserved schema keyword and will not be type-constrained.`
      );
  }
};
export {
  MikroValid
};
