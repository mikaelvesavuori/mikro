import readline from 'node:readline';
const rl = readline.createInterface({ input: process.stdin, output: process.stdout, terminal: false });
const r = rl.question('q? ');
console.log('returned:', typeof r);
rl.on('line', (l) => { console.log('line:', l); rl.close(); });
