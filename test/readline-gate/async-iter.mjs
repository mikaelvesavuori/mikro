import readline from 'node:readline';
async function main() {
  const rl = readline.createInterface({ input: process.stdin, output: process.stdout, terminal: false });
  for await (const line of rl) console.log('iter:', JSON.stringify(line));
  console.log('done');
}
main();
