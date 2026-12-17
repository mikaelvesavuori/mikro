/* pin — the NamedEvaluation law (spec IsAnonymousFunctionDefinition
 * + SetFunctionName): anonymous function/arrow/class definitions bound
 * somewhere simple take the binding's name — explicit names win, computed
 * references never infer (node truth), array elements never infer.
 * Byte-parity with node (make test). */
const lines = [];
const show = (label, v) => lines.push(label + ' => ' + JSON.stringify(v && v.name));

const fnVar = function() {};
const arrowVar = () => {};
const genVar = function*() {};
const clsVar = class {};
let assignLater; assignLater = function() {};
const named = function explicitName() {};
const namedArrow = () => {};
show('declarator-fn', fnVar);
show('declarator-arrow', arrowVar);
show('declarator-generator', genVar);
show('declarator-class', clsVar);
show('assign-ident', assignLater);
show('explicit-wins', named);
show('named-arrow-kept', namedArrow);

const obj = { plain: function() {}, arrow: () => {}, shorthand() {}, num: 5 };
show('object-plain', obj.plain);
show('object-arrow', obj.arrow);
show('object-shorthand', obj.shorthand);

const { objDest = function() {} } = {};
show('pattern-default', objDest);

const paramDefault = (p = function() {}) => p;
show('param-default', paramDefault());
const paramArrow = (p = () => 7) => p;
show('param-arrow', paramArrow());

class Fields {
  static pub = function() {};
  static priv = () => 'x';
  #priv = function() {};
  inst = () => 'y';
  get privName() { return this.#priv.name; }
}
show('static-public-field', Fields.pub);
show('static-arrow-field', Fields.priv);
show('instance-field', new Fields().inst);
lines.push('private-field => ' + JSON.stringify(new Fields().privName));
const inst = new Fields();
lines.push('private-field-raw => ' + JSON.stringify(inst.privName));

const computedKey = 'ck';
const noInferComputed = {};
noInferComputed[computedKey] = function() {};
lines.push('computed-member => ' + JSON.stringify(noInferComputed[computedKey].name));
lines.push('array-element => ' + JSON.stringify([function(){}][0].name));
lines.push('array-with-name => ' + JSON.stringify([function namedInArray(){}][0].name));

const K3 = class {};
show('class-expr-const', K3);

console.log(lines.join('\n'));
