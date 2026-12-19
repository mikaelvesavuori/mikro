process.stdin.pause();
process.stdin.resume();
process.stdin.setEncoding('utf8');
process.stdin.on('data', (c) => console.log('data:', JSON.stringify(c)));
process.stdin.on('end', () => console.log('end'));
