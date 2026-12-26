try {
  process.stdin.setEncoding('utf-9');
  console.log('no throw');
} catch (e) {
  console.log('threw:', e.constructor.name + ':', e.message);
}
