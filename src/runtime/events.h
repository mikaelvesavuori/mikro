/* node:events — EventEmitter, the exact measured surface. See events.c
 * for the full details; this header exists so modules.c can wire the ctor
 * export and register its methods proto at runtime-init. */
#ifndef MIKRO_EVENTS_H
#define MIKRO_EVENTS_H
#include "host.h"
#include "value.h"

const MNativeEntry* m_ee_ctor_natives(uint32_t* count);
/* the shared methods proto (cached after modules.c init); null before */
MObject* m_ee_methods_proto(void);
/* emit `event` with n args on an emitter-shaped object (engine-internal) */
void m_ee_emit_n(VM* vm, MValue emitter, const char* event, MValue* args, uint32_t argc);
/* same, but reports whether any listener ran (unhandledRejection policy) */
int m_ee_emit_n_handled(VM* vm, MValue emitter, const char* event, MValue* args, uint32_t argc);
const MNativeEntry* m_ee_methods_natives(uint32_t* count);
void ee_set_methods_proto(MObject* proto); /* exported for runtime init */
/* the shared on/once impls, for tiers that add a flow-on-attach side
 * effect (process.stdin); the thisv contract is the Emitter shape */
MValue m_ee_on_call(VM* vm, MValue thisv, MValue* args, uint32_t argc);
MValue m_ee_once_call(VM* vm, MValue thisv, MValue* args, uint32_t argc);

#endif
