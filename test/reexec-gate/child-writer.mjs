import { writeFileSync } from 'node:fs';
writeFileSync(process.env.MOLNOS_OUT, "probe=" + process.env.MOLNOS_PROBE + " home=" + String(process.env.HOME));
process.exit(0);
