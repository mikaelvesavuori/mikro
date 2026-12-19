process.stdin.setEncoding('base64');
process.stdin.on('data', (c) => console.log('base64:', c));
process.stdin.on('end', () => console.log('end'));
