import readline from 'node:readline';
const rl = readline.createInterface({ input: process.stdin, output: process.stdout, terminal: false });
rl.on('close', () => console.log('close event'));
rl.close();
rl.close();
console.log('after double close');
