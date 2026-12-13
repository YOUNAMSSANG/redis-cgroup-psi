/* PSI (Pressure Stall Information) based memory pressure handling.
 *
 * ----------------------------------------------------------------------------
 *
 * Copyright (c) 2026-Present, Donghyun Jang.
 * All rights reserved.
 *
 * Licensed under your choice of (a) the Redis Source Available License 2.0
 * (RSALv2); or (b) the Server Side Public License v1 (SSPLv1); or (c) the
 * GNU Affero General Public License v3 (AGPLv3).
 */

#ifndef __REDIS_PSI_H
#define __REDIS_PSI_H

#include "sds.h"
#include <stddef.h>

/** @file psi.h
 *  @brief Evict keys early when the whole system is under memory pressure.
 *
 *  Linux reports in /proc/pressure/memory how much time tasks spend waiting
 *  for memory. When the "some avg10" value reaches psi-memory-threshold, Redis
 *  lowers its eviction limit by psi-memory-shrink-percent of its dataset, so the
 *  least recently used keys are evicted before maxmemory is reached. When the
 *  value drops below half of the threshold the limit is removed again. */

/** Path of the kernel file that reports memory pressure. Can only be changed
 *  at compile time (for testing), never at runtime. */
#ifndef PSI_MEMORY_FILE
#define PSI_MEMORY_FILE "/proc/pressure/memory"
#endif

/** What Redis did about the latest memory pressure reading (INFO psi_eviction_action). */
typedef enum {
    PSI_ACTION_NONE = 0,           /**< No pressure, or the feature is disabled. */
    PSI_ACTION_SHRINK,             /**< Eviction limit lowered, keys are being evicted. */
    PSI_ACTION_SKIPPED_NOEVICTION, /**< Pressure, but maxmemory-policy is noeviction. */
    PSI_ACTION_SKIPPED_REPLICA,    /**< Pressure, but replicas do not evict on their own. */
    PSI_ACTION_UNAVAILABLE         /**< PSI cannot be read on this system. */
} psiAction;

void psiInit(void);
void psiCron(void);
unsigned long long psiGetEvictionLimit(void);
int psiApplyEvictOnPressureConfig(const char **err);
int psiApplyMaxmemoryPolicyConfig(const char **err);
void psiNoteMaxmemorySet(void);
sds psiGenInfoString(sds info);

#endif /* __REDIS_PSI_H */
