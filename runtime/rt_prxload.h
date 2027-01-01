/* Dynamic PSP PRX ELF loader, export resolver, and syscall bridge. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "psp_rt.h"

/* Load an unencrypted ELF PRX from memory buffer; returns kernel module UID or negative PSP error.
 * Non-ELF data (e.g. Sony ~SCE PRXs) returns a stub HLE module UID. */
int rt_prx_load_buf(const char *label, const uint8_t *data, size_t size, int high_mem);
int rt_prx_start(RtCtx *c, int modid, uint32_t argsize, uint32_t argp, uint32_t status_ptr);
int rt_prx_stop(RtCtx *c, int modid, uint32_t argsize, uint32_t argp, uint32_t status_ptr);
int rt_prx_unload(int modid);
int rt_prx_modid_by_addr(uint32_t addr);

/* True if guest address lies within any dynamically loaded PRX module. */
int rt_prx_contains(uint32_t addr);

/* Look up an exported function from loaded PRXs by (library name, NID). Returns 0 if not found. */
uint32_t rt_prx_find_export(const char *lib, uint32_t nid, uint32_t *out_gp);
uint32_t rt_prx_generation(void);

/* Dispatch a patched PRX import stub SYSCALL index. */
void rt_prx_syscall(RtCtx *c, uint32_t idx);

void rt_prx_report(void);
const char *rt_prx_active_label(void);
