process.stdin.setEncoding('utf8');
let buf = '';
process.stdin.on('data', (chunk) => { buf += chunk; });
process.stdin.on('end', () => { console.log('data:', JSON.stringify(buf)); console.log('end'); });
