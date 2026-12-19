import readline from 'node:readline/promises';
const rl = readline.createInterface({ input: process.stdin, output: process.stdout, terminal: false });
const answer = await rl.question('q? ');
console.log('answer:', JSON.stringify(answer));
rl.close();
