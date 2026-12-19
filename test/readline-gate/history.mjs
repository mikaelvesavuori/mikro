import readline from 'node:readline';
const rl = readline.createInterface({ input: process.stdin, output: process.stdout, terminal: false });
rl.on('line', (l) => console.log('line:', JSON.stringify(l)));
rl.on('close', () => console.log('history:', JSON.stringify(rl.history)));
