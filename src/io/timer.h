#ifndef MIKRO_TIMER_H
#define MIKRO_TIMER_H

#include "common.h"
#include "object.h"

typedef struct VM VM;

const MNativeEntry* m_set_timeout_natives(uint32_t* count);
const MNativeEntry* m_clear_timeout_natives(uint32_t* count);
const MNativeEntry* m_set_interval_natives(uint32_t* count);
const MNativeEntry* m_clear_interval_natives(uint32_t* count);
const MNativeEntry* m_set_immediate_natives(uint32_t* count);
const MNativeEntry* m_clear_immediate_natives(uint32_t* count);
const MNativeEntry* m_timer_natives(uint32_t* count);
struct MFn;
void m_timer_register_native_once(VM* vm, double delayMs, struct MFn* cb, MValue arg);

/* wall-clock pump API (see loop.c) */
int m_timer_live_count(void);
int m_timer_next_due_ms(void);
void m_timer_fire_due(VM* vm);

#endif
