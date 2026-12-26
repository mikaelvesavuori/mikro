var __create = Object.create;
var __defProp = Object.defineProperty;
var __getOwnPropDesc = Object.getOwnPropertyDescriptor;
var __getOwnPropNames = Object.getOwnPropertyNames;
var __getProtoOf = Object.getPrototypeOf;
var __hasOwnProp = Object.prototype.hasOwnProperty;
var __commonJS = (cb, mod) => function __require() {
  return mod || (0, cb[__getOwnPropNames(cb)[0]])((mod = { exports: {} }).exports, mod), mod.exports;
};
var __copyProps = (to, from, except, desc) => {
  if (from && typeof from === "object" || typeof from === "function") {
    for (let key of __getOwnPropNames(from))
      if (!__hasOwnProp.call(to, key) && key !== except)
        __defProp(to, key, { get: () => from[key], enumerable: !(desc = __getOwnPropDesc(from, key)) || desc.enumerable });
  }
  return to;
};
var __toESM = (mod, isNodeMode, target) => (target = mod != null ? __create(__getProtoOf(mod)) : {}, __copyProps(
  // If the importer is in node compatibility mode or this is not an ESM
  // file that has been converted to a CommonJS file using a Babel-
  // compatible transform (i.e. "__esModule" has not been set), then set
  // "default" to the CommonJS "module.exports" for node compatibility.
  isNodeMode || !mod || !mod.__esModule ? __defProp(target, "default", { value: mod, enumerable: true }) : target,
  mod
));

// ../mikrometric/node_modules/aws-metadata-utils/lib/index.js
var require_lib = __commonJS({
  "../mikrometric/node_modules/aws-metadata-utils/lib/index.js"(exports) {
    "use strict";
    Object.defineProperty(exports, "__esModule", { value: true });
    exports.getMetadata = exports.getCorrelationId = void 0;
    function produceCorrelationId(event, context) {
      if (event && event["detail"] && event["detail"]["metadata"] && event["detail"]["metadata"]["correlationId"])
        return event["detail"]["metadata"]["correlationId"];
      else if (event && event["headers"] && event["headers"]["x-correlation-id"])
        return event["headers"]["x-correlation-id"];
      else if (context && context["awsRequestId"])
        return context["awsRequestId"];
      return "";
    }
    function produceRegion(context) {
      if (context && context["invokedFunctionArn"])
        return context["invokedFunctionArn"].split(":")[3];
      return process.env.AWS_REGION || "";
    }
    function produceRuntime() {
      return process.env.AWS_EXECUTION_ENV || "";
    }
    function produceFunctionName(context) {
      if (context && context["functionName"])
        return context["functionName"];
      return process.env.AWS_LAMBDA_FUNCTION_NAME || "";
    }
    function produceFunctionMemorySize(context) {
      if (context && context["memoryLimitInMB"])
        return context["memoryLimitInMB"];
      return process.env.AWS_LAMBDA_FUNCTION_MEMORY_SIZE || "";
    }
    function produceFunctionVersion(context) {
      if (context && context["functionVersion"])
        return context["functionVersion"];
      return process.env.AWS_LAMBDA_FUNCTION_VERSION || "";
    }
    function produceResource(event) {
      if (event && event["detail-type"])
        return event["detail-type"];
      else if (event && event["path"])
        return event["path"];
      return "";
    }
    function produceUser(event) {
      if (event && event["requestContext"] && event["requestContext"]["identity"] && event["requestContext"]["identity"]["user"])
        return event["requestContext"]["identity"]["user"];
      return "";
    }
    function produceStage(event) {
      if (event && event["requestContext"] && event["requestContext"]["stage"])
        return event["requestContext"]["stage"];
      return "";
    }
    function produceViewerCountry(event) {
      if (event && event["headers"] && event["headers"]["CloudFront-Viewer-Country"])
        return event["headers"]["CloudFront-Viewer-Country"];
      return "";
    }
    function produceAccountId(event) {
      if (event && event["requestContext"] && event["requestContext"]["accountId"])
        return event["requestContext"]["accountId"];
      if (event && event["account"])
        return event["account"];
      return "";
    }
    function produceTimestampRequest(event) {
      if (event && event["requestContext"] && event["requestContext"]["requestTimeEpoch"])
        return event["requestContext"]["requestTimeEpoch"].toString();
      return "";
    }
    function getCorrelationId(event, context) {
      return produceCorrelationId(event, context);
    }
    exports.getCorrelationId = getCorrelationId;
    function getMetadata2(event, context) {
      return {
        accountId: produceAccountId(event),
        correlationId: produceCorrelationId(event, context),
        functionMemorySize: produceFunctionMemorySize(context),
        functionName: produceFunctionName(context),
        functionVersion: produceFunctionVersion(context),
        region: produceRegion(context),
        resource: produceResource(event),
        runtime: produceRuntime(),
        stage: produceStage(event),
        timestampRequest: produceTimestampRequest(event),
        user: produceUser(event),
        viewerCountry: produceViewerCountry(event)
      };
    }
    exports.getMetadata = getMetadata2;
  }
});

// ../mikrometric/src/domain/entities/MikroMetric.ts
var import_aws_metadata_utils = __toESM(require_lib(), 1);
import { randomUUID } from "crypto";

// ../mikrometric/src/application/errors/errors.ts
var MissingRequiredStartParamsError = class extends Error {
  constructor() {
    super();
    this.name = "MissingRequiredStartParamsError";
    const message = `Missing namespace and/or service name while initializing MikroMetric!`;
    this.message = message;
    console.error(message);
  }
};
var HasNonAsciiCharactersError = class extends Error {
  constructor() {
    super();
    this.name = "HasNonAsciiCharactersError";
    const message = `String contains non-ASCII characters!`;
    this.message = message;
    console.error(message);
  }
};
var CannotAddMoreItemsToArrayError = class extends Error {
  constructor(maximumLength) {
    super();
    this.name = "CannotAddMoreItemsToArrayError";
    const message = `Cannot add more than ${maximumLength} metrics to a single metric log!`;
    this.message = message;
    console.error(message);
  }
};
var LengthNotWithinBoundsError = class extends Error {
  constructor(maximumLength) {
    super();
    this.name = "LengthNotWithinBoundsError";
    const message = `Value must be between 1-${maximumLength} characters!`;
    this.message = message;
    console.error(message);
  }
};

// ../mikrometric/src/domain/entities/MikroMetric.ts
var MikroMetric = class _MikroMetric {
  static instance;
  static metadataConfig = {};
  static namespace;
  static serviceName;
  static event;
  static context;
  static correlationId;
  static metric;
  constructor(namespace, serviceName, event, context) {
    _MikroMetric.namespace = namespace;
    _MikroMetric.serviceName = serviceName;
    _MikroMetric.event = event || {};
    _MikroMetric.context = context || {};
    _MikroMetric.metadataConfig = {};
    _MikroMetric.correlationId = "";
    _MikroMetric.metric = this.createBaseMetricObject();
  }
  /**
   * @description This instantiates `MikroMetric`. In order to be able
   * to "remember" event and context we use a singleton pattern to
   * reuse the same logical instance.
   *
   * @example mikroMetric.start({ namespace: 'MyNamespace', serviceName: 'MyService' });
   */
  static start(input) {
    const namespace = input?.namespace || process.env.MIKROMETRIC_NAMESPACE || "";
    const serviceName = input?.serviceName || process.env.MIKROMETRIC_SERVICE_NAME || "";
    if (!namespace || !serviceName) throw new MissingRequiredStartParamsError();
    const event = input?.event || this.event;
    const context = input?.context || this.context;
    const metadataConfig = input?.metadataConfig || this.metadataConfig;
    const correlationId = input?.correlationId || this.correlationId || "";
    if (!_MikroMetric.instance)
      _MikroMetric.instance = new _MikroMetric(namespace, serviceName, event, context);
    _MikroMetric.metadataConfig = metadataConfig;
    _MikroMetric.namespace = namespace;
    _MikroMetric.serviceName = serviceName;
    _MikroMetric.event = event;
    _MikroMetric.context = context;
    _MikroMetric.correlationId = correlationId;
    return _MikroMetric.instance;
  }
  /**
   * @description Reset to fresh state.
   *
   * @example mikroMetric.reset();
   */
  reset() {
    _MikroMetric.instance = new _MikroMetric(_MikroMetric.namespace, _MikroMetric.serviceName);
  }
  /**
   * @description Set correlation ID manually, for example for use in cross-boundary calls.
   *
   * This value will be propagated to all future metrics.
   */
  setCorrelationId(correlationId) {
    _MikroMetric.correlationId = correlationId;
  }
  /**
   * @description Set the namespace for the metric log.
   *
   * @example mikroMetric.setNamespace('MyNamespace');
   */
  setNamespace(namespace) {
    this.hasNonAsciiCharacters(namespace);
    this.isLengthWithinBounds(namespace, 255);
    _MikroMetric.namespace = namespace;
  }
  /**
   * @description Get the current namespace.
   */
  getNamespace() {
    return _MikroMetric.namespace;
  }
  /**
   * @description Get the current service name.
   */
  getServiceName() {
    return _MikroMetric.serviceName;
  }
  /**
   * @description Put a dimension onto the metric log.
   *
   * From the AWS docs: "A `dimension` is a name/value pair that is part of the identity of a metric. You can assign up to 30 dimensions to a metric".
   *
   * @example mikroMetric.putDimension('User', 'Sam Person');
   *
   * @see https://docs.aws.amazon.com/AmazonCloudWatch/latest/monitoring/cloudwatch_concepts.html#Dimension
   */
  putDimension(key, value) {
    this.hasNonAsciiCharacters(key);
    this.hasNonAsciiCharacters(value);
    this.isLengthWithinBounds(key, 255);
    this.isLengthWithinBounds(value, 1024);
    this.canAddMoreItemsToArray(_MikroMetric.metric._aws.CloudWatchMetrics[0].Dimensions[0], 30);
    this.setProperty(key, value);
    _MikroMetric.metric._aws.CloudWatchMetrics[0].Dimensions[0].push(key);
  }
  /**
   * @description Put a metric onto the metric log.
   *
   * @example mikroMetric.putMetric('Duration', 83, 'Milliseconds');
   *
   * @see https://docs.aws.amazon.com/AmazonCloudWatch/latest/monitoring/CloudWatch_Embedded_Metric_Format_Specification.html#CloudWatch_Embedded_Metric_Format_Specification_structure_metricdefinition
   */
  putMetric(key, value, unit) {
    this.hasNonAsciiCharacters(key);
    this.isLengthWithinBounds(key, 255);
    this.canAddMoreItemsToArray(_MikroMetric.metric._aws.CloudWatchMetrics[0].Metrics, 100);
    this.setProperty(key, value);
    _MikroMetric.metric._aws.CloudWatchMetrics[0].Metrics.push({
      Name: key,
      Unit: unit || "None"
    });
  }
  /**
   * @description Set a property onto the metric log.
   *
   * These will be shown in CloudWatch Logs (Insights) but _not_ in CloudWatch Metrics.
   *
   * @example mikroMetric.setProperty('RequestId', '422b1569-16f6-4a03-b8f0-fe3fd9b100f8');
   */
  setProperty(key, value) {
    this.hasNonAsciiCharacters(key);
    this.isLengthWithinBounds(key, 255);
    _MikroMetric.metric[key] = value;
  }
  /**
   * @description "Flush" your metric log, which in plain English means "send it".
   * The log will be picked up by CloudWatch Metrics automatically through the log format.
   *
   * @example mikroMetric.flush();
   */
  flush() {
    const metric = this.createMetricObject();
    process.stdout.write(JSON.stringify(metric) + "\n");
    this.reset();
    return metric;
  }
  /**
   * @description Create the base AWS EMF object shape.
   *
   * @see https://docs.aws.amazon.com/AmazonCloudWatch/latest/monitoring/CloudWatch_Embedded_Metric_Format_Specification.html
   * @see https://docs.aws.amazon.com/lambda/latest/dg/configuration-envvars.html
   */
  createBaseMetricObject() {
    return {
      service: _MikroMetric.serviceName,
      _aws: {
        Timestamp: Date.now(),
        CloudWatchMetrics: [
          {
            Namespace: _MikroMetric.namespace,
            Dimensions: [["service"]],
            Metrics: []
          }
        ]
      }
    };
  }
  /**
   * @description Create the metric object.
   */
  createMetricObject() {
    const completeMetric = this.sortOutput({
      ...this.createDynamicMetadata(),
      ..._MikroMetric.metadataConfig,
      ..._MikroMetric.metric
    });
    const filtered = this.filterMetadata(completeMetric);
    return JSON.parse(JSON.stringify(filtered));
  }
  /**
   * @description Get dynamic metadata with `aws-metadata-utils` and
   * add some extra bits on top.
   */
  createDynamicMetadata() {
    const metadata = (0, import_aws_metadata_utils.getMetadata)(_MikroMetric.event, _MikroMetric.context);
    const timeNow = Date.now();
    return {
      ...metadata,
      correlationId: _MikroMetric.correlationId || metadata.correlationId,
      id: randomUUID(),
      timestamp: new Date(timeNow).toISOString(),
      timestampEpoch: `${timeNow}`
    };
  }
  /**
   * @description Check if a string contains any non-ASCII characters.
   */
  hasNonAsciiCharacters(stringToTest) {
    if ([...stringToTest].some((character) => character.charCodeAt(0) > 127))
      throw new HasNonAsciiCharactersError();
  }
  /**
   * @description Validate if the length of an array is within acceptable bounds.
   */
  canAddMoreItemsToArray(array, maximumLength) {
    if (array.length > maximumLength) throw new CannotAddMoreItemsToArrayError(maximumLength);
  }
  /**
   * @description Validate if the length of a string is within acceptable bounds.
   */
  isLengthWithinBounds(value, maximumLength) {
    if (value.length === 0 || value.length > maximumLength)
      throw new LengthNotWithinBoundsError(maximumLength);
  }
  /**
   * @description Filter metadata from empties.
   */
  filterMetadata(metadata) {
    const filteredMetadata = {};
    Object.entries(metadata).forEach((entry) => {
      const [key, value] = entry;
      if (value || value === 0) filteredMetadata[key] = value;
    });
    return filteredMetadata;
  }
  /**
   * @description Alphabetically sort the fields in the log object.
   */
  sortOutput(input) {
    const sortedOutput = {};
    Object.entries(input).sort().forEach(([key, value]) => sortedOutput[key] = value);
    return sortedOutput;
  }
};
export {
  MikroMetric
};
