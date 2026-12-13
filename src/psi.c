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

/** @file psi.c
 *  @brief Evict least recently used keys before the system runs out of memory.
 *
 *  How it works:
 *  - psiCron() reads /proc/pressure/memory once per second and keeps the
 *    "some avg10" and "full avg10" values for INFO, even when the feature is off.
 *  - When psi-memory-evict-on-pressure is yes and "some avg10" reaches
 *    psi-memory-threshold, a pressure episode starts: the eviction limit is set
 *    to the current memory usage minus psi-memory-shrink-percent of the dataset.
 *    evict.c then evicts keys down to that limit, following maxmemory-policy.
 *  - The limit is lowered once per episode. If maxmemory-policy is switched to
 *    noeviction and back during the episode, the limit is restored, and raised
 *    only if the data grew meanwhile, so that one restore never evicts more than
 *    psi-memory-shrink-percent of the dataset. When "some avg10" drops below
 *    half of the threshold the episode ends and the limit is removed.
 *  - The PSI limit only makes Redis evict earlier. It never makes Redis reject
 *    writes: only a real maxmemory breach does that (see processCommand()).
 *  - If neither maxmemory nor maxmemory-policy were configured by the user, the
 *    policy is switched from noeviction to allkeys-lru, so that pressure can
 *    actually evict keys. A policy chosen by the user is never changed. */

#include "server.h"
#include "psi.h"

/** Consecutive read failures after which PSI is treated as unavailable. */
#define PSI_MAX_READ_FAILURES 5

static int psi_read_failures = 0;

/* Limit applied in the current episode, kept so that a policy change back to an
 * evicting policy restores it instead of shrinking a second time. */
static unsigned long long psi_episode_limit = 0;

/** Read the "some avg10" and "full avg10" values of memory pressure.
 *  @param some  Out: percentage of time at least one task waited for memory.
 *  @param full  Out: percentage of time all tasks waited for memory.
 *  @return C_OK on success, C_ERR if the file is missing or malformed. */
static int psiReadMemoryPressure(double *some, double *full) {
    char line[256];
    int found_some = 0;
    FILE *fp = fopen(PSI_MEMORY_FILE, "r");
    if (!fp) return C_ERR;

    *some = 0;
    *full = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "some avg10=%lf", some) == 1) found_some = 1;
        else sscanf(line, "full avg10=%lf", full);
    }
    fclose(fp);
    if (!found_some || *some < 0 || *some > 100) return C_ERR;
    return C_OK;
}

/** @return 1 if the configured policy can evict keys, 0 for noeviction. */
static int psiPolicyCanEvict(void) {
    return server.maxmemory_policy != MAXMEMORY_NO_EVICTION;
}

/** Switch maxmemory-policy from noeviction to allkeys-lru, but only when the
 *  user configured neither maxmemory nor maxmemory-policy. Called at startup
 *  and when psi-memory-evict-on-pressure is turned on with CONFIG SET. */
static void psiMaybeAutoSetPolicy(void) {
    if (!server.psi_evict_on_pressure || !server.psi_available) return;
    if (server.psi_policy_user_set || server.psi_maxmemory_user_set) return;
    if (server.maxmemory || server.maxmemory_policy != MAXMEMORY_NO_EVICTION) return;

    server.maxmemory_policy = MAXMEMORY_ALLKEYS_LRU;
    server.psi_policy_auto_set = 1;
    serverLog(LL_NOTICE, "[PSI-AUTO] Neither maxmemory nor maxmemory-policy is configured: "
        "maxmemory-policy set to allkeys-lru so memory pressure can evict "
        "least recently used keys.");
}

/** Undo psiMaybeAutoSetPolicy() when the feature is turned off, unless the
 *  user changed maxmemory-policy in the meantime. */
static void psiRevertAutoPolicy(void) {
    if (!server.psi_policy_auto_set) return;
    server.psi_policy_auto_set = 0;
    if (server.maxmemory_policy != MAXMEMORY_ALLKEYS_LRU) return;
    server.maxmemory_policy = MAXMEMORY_NO_EVICTION;
    serverLog(LL_NOTICE, "[PSI-AUTO] psi-memory-evict-on-pressure disabled: "
        "maxmemory-policy restored to noeviction.");
}

/** Lower the eviction limit by psi-memory-shrink-percent of the dataset and
 *  start evicting in the background, even if no command arrives.
 *
 *  The limit is lowered once per episode. When the policy comes back from
 *  noeviction during the same episode, the limit becomes the larger of the
 *  limit already applied and "current usage minus psi-memory-shrink-percent of
 *  the dataset": switching back and forth never lowers it again, and data
 *  written while eviction was paused is not evicted by more than that share at
 *  once. */
static void psiStartShrink(void) {
    size_t used = zmalloc_used_memory();
    size_t overhead = freeMemoryGetNotCountedMemory();
    used = (used > overhead) ? used - overhead : 0;

    /* Base the amount on the dataset, not on total memory: memory that is not
     * keys (buffers, dictionaries) cannot be freed by evicting keys. */
    struct redisMemOverhead *mh = getMemoryOverheadData();
    size_t tofree = (size_t)((double)mh->dataset * server.psi_memory_shrink_percent / 100.0);
    freeMemoryOverheadData(mh);
    unsigned long long limit = (used > tofree) ? used - tofree : 1;

    server.psi_action = PSI_ACTION_SHRINK;
    if (psi_episode_limit) {
        if (limit <= psi_episode_limit) {
            server.psi_eviction_limit = psi_episode_limit;
            serverLog(LL_WARNING, "[PSI-PRESSURE] Eviction limit was already "
                "lowered once in this pressure episode: restoring the same "
                "limit (%llu bytes), not lowering it again.", psi_episode_limit);
        } else {
            server.psi_eviction_limit = limit;
            serverLog(LL_WARNING, "[PSI-PRESSURE] Data grew while eviction was "
                "paused in this pressure episode: setting eviction limit to "
                "%llu bytes instead of the earlier %llu bytes, so that at most "
                "%d%% of the dataset is evicted at once.", limit,
                psi_episode_limit, server.psi_memory_shrink_percent);
            psi_episode_limit = limit;
        }
        startEvictionTimeProc();
        return;
    }

    server.psi_eviction_limit = limit;
    psi_episode_limit = limit;
    serverLog(LL_WARNING, "[PSI-PRESSURE] Memory pressure detected "
        "(some avg10=%.2f%%, threshold %d%%): lowering eviction limit from "
        "%zu to %llu bytes (%d%% of the dataset).",
        server.psi_some_avg10, server.psi_memory_threshold, used,
        server.psi_eviction_limit, server.psi_memory_shrink_percent);
    startEvictionTimeProc();
}

/** Begin a pressure episode: shrink, or only report if eviction is not possible. */
static void psiStartPressure(void) {
    server.psi_pressure_active = 1;
    server.psi_pressure_count++;

    if (server.masterhost && server.repl_slave_ignore_maxmemory) {
        server.psi_action = PSI_ACTION_SKIPPED_REPLICA;
        serverLog(LL_WARNING, "[PSI-PRESSURE] Memory pressure detected "
            "(some avg10=%.2f%%, threshold %d%%): this replica follows its "
            "master and does not evict keys, only reporting.",
            server.psi_some_avg10, server.psi_memory_threshold);
    } else if (!psiPolicyCanEvict()) {
        server.psi_action = PSI_ACTION_SKIPPED_NOEVICTION;
        serverLog(LL_WARNING, "[PSI-PRESSURE] Memory pressure detected "
            "(some avg10=%.2f%%, threshold %d%%): maxmemory-policy is "
            "noeviction, not evicting keys, only reporting.",
            server.psi_some_avg10, server.psi_memory_threshold);
    } else {
        psiStartShrink();
    }
}

/** End the current pressure episode and remove the PSI eviction limit.
 *  @param reason Text for the log line. */
static void psiEndPressure(const char *reason) {
    if (!server.psi_pressure_active) return;
    server.psi_pressure_active = 0;
    server.psi_eviction_limit = 0;
    psi_episode_limit = 0;
    server.psi_action = PSI_ACTION_NONE;
    serverLog(LL_NOTICE, "[PSI-RELIEF] Memory pressure over (%s): "
        "eviction limit removed.", reason);
}

/** Follow maxmemory-policy changes made during a pressure episode. */
static void psiUpdatePressure(void) {
    if (server.psi_action == PSI_ACTION_SHRINK && !psiPolicyCanEvict()) {
        server.psi_eviction_limit = 0;
        server.psi_action = PSI_ACTION_SKIPPED_NOEVICTION;
        serverLog(LL_WARNING, "[PSI-PRESSURE] maxmemory-policy changed to "
            "noeviction during memory pressure: eviction limit removed, "
            "only reporting.");
    } else if (server.psi_action == PSI_ACTION_SKIPPED_NOEVICTION && psiPolicyCanEvict()) {
        psiStartShrink();
    }
}

/** Check at startup whether PSI can be read and apply the startup policy rule.
 *  Called from initServer(), after the cgroup limit has been applied. */
void psiInit(void) {
    double some, full;

    server.psi_policy_user_set = configIsSetByUser("maxmemory-policy");
    server.psi_maxmemory_user_set = configIsSetByUser("maxmemory");
    if (server.sentinel_mode) return;

    if (psiReadMemoryPressure(&some, &full) == C_OK) {
        server.psi_available = 1;
        server.psi_some_avg10 = some;
        server.psi_full_avg10 = full;
        psiMaybeAutoSetPolicy();
    } else {
        server.psi_available = 0;
        serverLog(LL_WARNING, "WARNING PSI is not available (%s cannot be read, "
            "Linux 4.20+ with PSI enabled is required). "
            "psi-memory-evict-on-pressure will have no effect.", PSI_MEMORY_FILE);
    }
}

/** Read memory pressure and start or end pressure episodes.
 *  Called once per second from serverCron(). */
void psiCron(void) {
    double some, full;
    if (server.sentinel_mode) return;

    if (psiReadMemoryPressure(&some, &full) == C_ERR) {
        if (server.psi_available && ++psi_read_failures >= PSI_MAX_READ_FAILURES) {
            server.psi_available = 0;
            psiEndPressure("PSI could not be read");
            serverLog(LL_WARNING, "WARNING Reading %s failed %d times in a row. "
                "PSI based eviction is suspended until it can be read again.",
                PSI_MEMORY_FILE, PSI_MAX_READ_FAILURES);
        }
        return;
    }
    psi_read_failures = 0;
    if (!server.psi_available) {
        server.psi_available = 1;
        serverLog(LL_NOTICE, "PSI memory pressure information can be read again.");
    }
    server.psi_some_avg10 = some;
    server.psi_full_avg10 = full;

    if (!server.psi_evict_on_pressure) return;
    if (!server.psi_pressure_active) {
        if (some >= server.psi_memory_threshold) psiStartPressure();
    } else if (some < server.psi_memory_threshold / 2.0) {
        psiEndPressure("some avg10 below half of psi-memory-threshold");
    } else {
        psiUpdatePressure();
    }
}

/** @return The eviction limit set by PSI in bytes, or 0 when not active. */
unsigned long long psiGetEvictionLimit(void) {
    return server.psi_eviction_limit;
}

/** CONFIG SET apply function of psi-memory-evict-on-pressure.
 *  Turning it on applies the policy rule right away. Turning it off removes
 *  the PSI eviction limit and restores a policy changed by PSI. */
int psiApplyEvictOnPressureConfig(const char **err) {
    if (server.psi_evict_on_pressure) {
        if (!server.psi_available) {
            *err = "PSI is not available on this system "
                   "(" PSI_MEMORY_FILE " cannot be read, Linux 4.20+ is required)";
            return 0;
        }
        psiMaybeAutoSetPolicy();
    } else {
        psiEndPressure("psi-memory-evict-on-pressure disabled");
        psiRevertAutoPolicy();
    }
    return 1;
}

/** CONFIG SET apply function of maxmemory-policy: from now on the policy
 *  belongs to the user and PSI will neither change nor restore it. */
int psiApplyMaxmemoryPolicyConfig(const char **err) {
    UNUSED(err);
    server.psi_policy_user_set = 1;
    server.psi_policy_auto_set = 0;
    return 1;
}

/** Called when maxmemory is set with CONFIG SET. */
void psiNoteMaxmemorySet(void) {
    server.psi_maxmemory_user_set = 1;
}

/** Append the PSI fields to the INFO memory section. */
sds psiGenInfoString(sds info) {
    static const char *action_names[] = {
        "none", "shrink", "skipped_noeviction", "skipped_replica", "unavailable"};
    int action = server.psi_available ? server.psi_action : PSI_ACTION_UNAVAILABLE;

    return sdscatprintf(info,
        "psi_available:%d\r\n"
        "psi_memory_some_avg10:%.2f\r\n"
        "psi_memory_full_avg10:%.2f\r\n"
        "psi_memory_threshold:%d\r\n"
        "psi_pressure_active:%d\r\n"
        "psi_eviction_action:%s\r\n"
        "psi_eviction_limit:%llu\r\n"
        "psi_pressure_count:%lld\r\n",
        server.psi_available,
        server.psi_some_avg10,
        server.psi_full_avg10,
        server.psi_memory_threshold,
        server.psi_pressure_active,
        action_names[action],
        server.psi_eviction_limit,
        server.psi_pressure_count);
}
