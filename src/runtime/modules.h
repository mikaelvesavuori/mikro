#ifndef MIKRO_MODULES_H
#define MIKRO_MODULES_H

/* node:* builtin module surface — the exact measured set from the
 * platform API contract. All I/O is synchronous; promises settle inline. */

#include "common.h"
#include "object.h"
#include "value.h"

typedef struct VM VM;

const MNativeEntry* m_fs_natives(uint32_t* count);
const MNativeEntry* m_fs_promises_natives(uint32_t* count);
const MNativeEntry* m_path_natives(uint32_t* count);
const MNativeEntry* m_crypto_natives(uint32_t* count);
const MNativeEntry* m_cipher_methods_natives(uint32_t* count);
/* node:url / URL globals live in url.c */
#include "url.h"
#include "events.h"

const MNativeEntry* m_hash_natives(uint32_t* count);
const MNativeEntry* m_dirent_natives(uint32_t* count);
const MNativeEntry* m_handle_natives(uint32_t* count);
const MNativeEntry* m_stat_natives(uint32_t* count);

int m_module_index(const char* specifier);      /* -1: not a builtin */
int m_module_index_n(const char* bytes, uint32_t len);
MValue m_module_namespace(int idx);
uint32_t m_module_count(void);
const char* m_module_specifier(int idx);
void m_module_namespaces_init(VM* vm);

#endif
