import { writeFileSync } from 'node:fs';
// mid-run crash: the child does observable work, then dies by an
// uncaught exception — the parent must report the death, not a hang,
// not a clean exit, and never timedOut
writeFileSync(process.env.MOLNOS_OUT, "crashed-after-work");
throw new Error("kaboom");
