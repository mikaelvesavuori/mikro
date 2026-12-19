process.stdin.setEncoding('hex');
process.stdin.on('data', (c) => console.log('hex:', c));
process.stdin.on('end', () => console.log('end'));
