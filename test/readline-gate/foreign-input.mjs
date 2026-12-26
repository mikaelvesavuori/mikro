import readline from 'node:readline';
try {
  readline.createInterface({ input: {} });
  console.log('no refusal');
} catch (e) {
  console.log('refused:', e.message.split('\n')[0]);
}
