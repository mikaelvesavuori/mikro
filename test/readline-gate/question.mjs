import readline from 'node:readline';
const rl = readline.createInterface({ input: process.stdin, output: process.stdout, terminal: false });
rl.question('name? ', (answer) => {
  console.log('got:', JSON.stringify(answer));
  rl.close();
});
