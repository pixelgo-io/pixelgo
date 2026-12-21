#include "metrics.h"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "log.h"

/*
 * The shared block.
 *
 * Laid out once, before any fork, and never resized - which is why every table
 * in it is fixed. A growing structure in shared memory would need the children
 * to agree about where it moved to, and they cannot talk.
 */
/* One agent's slot. Named rather than anonymous so the functions that take a
   pointer to it can say what they take. */
typedef struct {
    int  taken;
    char id[METRICS_ID_MAX];

    long tool_calls;
    long tool_errors;
    long sandbox_refusals;
    long repeated_calls;
    long tool_ms;
    long approval_waits;
    long approvals_denied;
    long approval_wait_ms;

    /* The recent call hashes, as a ring. `next` is where the following hash
       goes. Not atomic as a whole: two processes writing the ring of the SAME
       agent at once can lose a repeat, and a lost repeat is a counter that is
       slightly low rather than a corrupted one. Locking here would mean a lock
       held across a tool call's lifetime, which is a worse trade for a
       diagnostic. */
    unsigned long long recent[METRICS_RECENT_CALLS];
    int                next;
} slot_t;

/* One tool's slot. Claimed the same way as an agent's, and for the same
   reason: two job children can arrive at the same moment. */
typedef struct {
    int  taken;
    char name[METRICS_TOOL_NAME_MAX];

    long calls;
    long errors;
    long tool_ms;
} tool_slot_t;

typedef struct {
    long started_unix;

    long tool_calls;
    long tool_errors;
    long sandbox_refusals;
    long repeated_calls;
    long tool_ms;
    long approval_waits;
    long approvals_denied;
    long approval_wait_ms;
    long agents_dropped;
    long tools_dropped;

    /*
     * The per-agent table.
     *
     * A slot is claimed by writing its id, and the claim has to be atomic
     * because two job children can meet here at the same moment. `taken` is
     * the flag that is compare-exchanged; the id is written after winning it,
     * and a reader that sees `taken` without an id yet reads an empty string,
     * which is harmless - it is one snapshot early.
     */
    slot_t agents[METRICS_MAX_AGENTS];

    /* The per-tool table. Same claiming rules as the agent table above. */
    tool_slot_t tools[METRICS_MAX_TOOLS];
} metrics_block_t;

static metrics_block_t *g_block = NULL;

int metrics_init(void) {
    if (g_block) return 0;

    void *p = mmap(NULL, sizeof(metrics_block_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        /* Reported and not fatal. A server that cannot count is still a server;
           one that refuses to start because it cannot count is worse than the
           problem. */
        LOG_W("metrics: could not map the shared counters - running without them");
        g_block = NULL;
        return -1;
    }
    g_block = (metrics_block_t *)p;
    memset(g_block, 0, sizeof(*g_block));
    g_block->started_unix = (long)time(NULL);
    LOG_I("metrics: counters ready (%d agent slots)", METRICS_MAX_AGENTS);
    return 0;
}

void metrics_shutdown(void) {
    if (!g_block) return;
    munmap(g_block, sizeof(metrics_block_t));
    g_block = NULL;
}

unsigned long long metrics_call_hash(const char *tool_name, const char *input_json) {
    /* FNV-1a, the same constants history.c uses, over the name and then the
       input. Two calls hash alike exactly when both parts match, which is what
       "the same call again" means. */
    unsigned long long h = 1469598103934665603ULL;
    for (const char *p = tool_name; p && *p; p++) {
        h ^= (unsigned char)*p;
        h *= 1099511628211ULL;
    }
    for (const char *p = input_json; p && *p; p++) {
        h ^= (unsigned char)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

/*
 * Finds this agent's slot, claiming a free one if it has none.
 *
 * Returns NULL when the table is full, and counts that: a breakdown that does
 * not add up to the totals has to be able to say why.
 */
static slot_t *slot_for(const char *agent_id) {
    if (!g_block || !agent_id || !*agent_id) return NULL;

    for (int i = 0; i < METRICS_MAX_AGENTS; i++) {
        if (__atomic_load_n(&g_block->agents[i].taken, __ATOMIC_ACQUIRE) &&
            strncmp(g_block->agents[i].id, agent_id, METRICS_ID_MAX - 1) == 0) {
            return &g_block->agents[i];
        }
    }
    for (int i = 0; i < METRICS_MAX_AGENTS; i++) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_block->agents[i].taken, &expected, 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            /* Won the slot. The id is copied after the flag, so a reader can
               see a taken slot with an empty id for an instant - one snapshot
               early, and never wrong. */
            snprintf(g_block->agents[i].id, METRICS_ID_MAX, "%s", agent_id);
            return &g_block->agents[i];
        }
        /* Lost the race, and the winner may be this same agent arriving from
           another process. Checked rather than assumed, or two slots would
           hold one agent. */
        if (strncmp(g_block->agents[i].id, agent_id, METRICS_ID_MAX - 1) == 0) {
            return &g_block->agents[i];
        }
    }
    __atomic_fetch_add(&g_block->agents_dropped, 1, __ATOMIC_RELAXED);
    return NULL;
}

/*
 * Finds this tool's slot, claiming a free one if it has none.
 *
 * The same shape as slot_for, deliberately: two tables with the same rules are
 * easier to trust than one clever table that holds both.
 */
static tool_slot_t *tool_slot_for(const char *name) {
    if (!g_block || !name || !*name) return NULL;

    for (int i = 0; i < METRICS_MAX_TOOLS; i++) {
        if (__atomic_load_n(&g_block->tools[i].taken, __ATOMIC_ACQUIRE) &&
            strncmp(g_block->tools[i].name, name, METRICS_TOOL_NAME_MAX - 1) == 0) {
            return &g_block->tools[i];
        }
    }
    for (int i = 0; i < METRICS_MAX_TOOLS; i++) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_block->tools[i].taken, &expected, 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            snprintf(g_block->tools[i].name, METRICS_TOOL_NAME_MAX, "%s", name);
            return &g_block->tools[i];
        }
        if (strncmp(g_block->tools[i].name, name, METRICS_TOOL_NAME_MAX - 1) == 0) {
            return &g_block->tools[i];
        }
    }
    __atomic_fetch_add(&g_block->tools_dropped, 1, __ATOMIC_RELAXED);
    return NULL;
}

/* Records the hash and says whether it was already there. */
static int seen_recently(slot_t *s, unsigned long long h) {
    int found = 0;
    for (int i = 0; i < METRICS_RECENT_CALLS; i++) {
        if (__atomic_load_n(&s->recent[i], __ATOMIC_RELAXED) == h) {
            found = 1;
            break;
        }
    }
    int at = __atomic_fetch_add(&s->next, 1, __ATOMIC_RELAXED) % METRICS_RECENT_CALLS;
    __atomic_store_n(&s->recent[at], h, __ATOMIC_RELAXED);
    return found;
}

void metrics_tool_call(const char *agent_id, const char *tool_name, int ok,
                       unsigned long long call_hash, long duration_ms) {
    if (!g_block) return;

    /* A negative duration would mean the clock went backwards between the two
       readings. Dropped rather than subtracted, because a total that can go
       down is worse than one that is occasionally short. */
    if (duration_ms < 0) duration_ms = 0;

    __atomic_fetch_add(&g_block->tool_calls, 1, __ATOMIC_RELAXED);
    if (!ok) __atomic_fetch_add(&g_block->tool_errors, 1, __ATOMIC_RELAXED);
    if (duration_ms) __atomic_fetch_add(&g_block->tool_ms, duration_ms, __ATOMIC_RELAXED);

    slot_t *s = slot_for(agent_id);
    if (s) {
        __atomic_fetch_add(&s->tool_calls, 1, __ATOMIC_RELAXED);
        if (!ok) __atomic_fetch_add(&s->tool_errors, 1, __ATOMIC_RELAXED);
        if (duration_ms) __atomic_fetch_add(&s->tool_ms, duration_ms, __ATOMIC_RELAXED);
    }

    tool_slot_t *t = tool_slot_for(tool_name);
    if (t) {
        __atomic_fetch_add(&t->calls, 1, __ATOMIC_RELAXED);
        if (!ok) __atomic_fetch_add(&t->errors, 1, __ATOMIC_RELAXED);
        if (duration_ms) __atomic_fetch_add(&t->tool_ms, duration_ms, __ATOMIC_RELAXED);
    }

    /* A hash of zero means the caller had nothing to hash. Skipped rather than
       counted, or every such call would look like a repeat of every other. */
    if (call_hash && s && seen_recently(s, call_hash)) {
        __atomic_fetch_add(&g_block->repeated_calls, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->repeated_calls, 1, __ATOMIC_RELAXED);
    }
}

void metrics_approval_wait(const char *agent_id, int granted, long duration_ms) {
    if (!g_block) return;
    if (duration_ms < 0) duration_ms = 0;

    __atomic_fetch_add(&g_block->approval_waits, 1, __ATOMIC_RELAXED);
    if (!granted) __atomic_fetch_add(&g_block->approvals_denied, 1, __ATOMIC_RELAXED);
    if (duration_ms)
        __atomic_fetch_add(&g_block->approval_wait_ms, duration_ms, __ATOMIC_RELAXED);

    slot_t *s = slot_for(agent_id);
    if (s) {
        __atomic_fetch_add(&s->approval_waits, 1, __ATOMIC_RELAXED);
        if (!granted) __atomic_fetch_add(&s->approvals_denied, 1, __ATOMIC_RELAXED);
        if (duration_ms)
            __atomic_fetch_add(&s->approval_wait_ms, duration_ms, __ATOMIC_RELAXED);
    }
}

void metrics_sandbox_refusal(const char *agent_id) {
    if (!g_block) return;

    __atomic_fetch_add(&g_block->sandbox_refusals, 1, __ATOMIC_RELAXED);

    slot_t *s = slot_for(agent_id);
    if (s) __atomic_fetch_add(&s->sandbox_refusals, 1, __ATOMIC_RELAXED);
}

void metrics_read(metrics_snapshot_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!g_block) return;

    out->enabled = 1;
    out->started_unix = g_block->started_unix;
    out->uptime_seconds = (long)time(NULL) - g_block->started_unix;
    if (out->uptime_seconds < 0) out->uptime_seconds = 0;

    out->tool_calls = __atomic_load_n(&g_block->tool_calls, __ATOMIC_RELAXED);
    out->tool_errors = __atomic_load_n(&g_block->tool_errors, __ATOMIC_RELAXED);
    out->sandbox_refusals = __atomic_load_n(&g_block->sandbox_refusals, __ATOMIC_RELAXED);
    out->repeated_calls = __atomic_load_n(&g_block->repeated_calls, __ATOMIC_RELAXED);
    out->tool_ms = __atomic_load_n(&g_block->tool_ms, __ATOMIC_RELAXED);
    out->approval_waits = __atomic_load_n(&g_block->approval_waits, __ATOMIC_RELAXED);
    out->approvals_denied =
        __atomic_load_n(&g_block->approvals_denied, __ATOMIC_RELAXED);
    out->approval_wait_ms =
        __atomic_load_n(&g_block->approval_wait_ms, __ATOMIC_RELAXED);
    out->agents_dropped = __atomic_load_n(&g_block->agents_dropped, __ATOMIC_RELAXED);
    out->tools_dropped = __atomic_load_n(&g_block->tools_dropped, __ATOMIC_RELAXED);

    /*
     * The totals are read before the breakdown, so a snapshot taken while work
     * is happening can show a total slightly ahead of the per-agent sum. That
     * is the right way round: a reader that compares them should see the
     * breakdown lagging, not exceeding, which would look like a bug in the
     * counting rather than in the clock.
     */
    for (int i = 0; i < METRICS_MAX_AGENTS; i++) {
        if (!__atomic_load_n(&g_block->agents[i].taken, __ATOMIC_ACQUIRE)) continue;
        metrics_agent_t *a = &out->agents[out->agent_count];
        snprintf(a->id, sizeof(a->id), "%s", g_block->agents[i].id);
        a->tool_calls = __atomic_load_n(&g_block->agents[i].tool_calls, __ATOMIC_RELAXED);
        a->tool_errors = __atomic_load_n(&g_block->agents[i].tool_errors, __ATOMIC_RELAXED);
        a->sandbox_refusals =
            __atomic_load_n(&g_block->agents[i].sandbox_refusals, __ATOMIC_RELAXED);
        a->repeated_calls =
            __atomic_load_n(&g_block->agents[i].repeated_calls, __ATOMIC_RELAXED);
        a->tool_ms = __atomic_load_n(&g_block->agents[i].tool_ms, __ATOMIC_RELAXED);
        a->approval_waits =
            __atomic_load_n(&g_block->agents[i].approval_waits, __ATOMIC_RELAXED);
        a->approvals_denied =
            __atomic_load_n(&g_block->agents[i].approvals_denied, __ATOMIC_RELAXED);
        a->approval_wait_ms =
            __atomic_load_n(&g_block->agents[i].approval_wait_ms, __ATOMIC_RELAXED);
        out->agent_count++;
    }

    for (int i = 0; i < METRICS_MAX_TOOLS; i++) {
        if (!__atomic_load_n(&g_block->tools[i].taken, __ATOMIC_ACQUIRE)) continue;
        metrics_tool_t *t = &out->tools[out->tool_count];
        snprintf(t->name, sizeof(t->name), "%s", g_block->tools[i].name);
        t->calls = __atomic_load_n(&g_block->tools[i].calls, __ATOMIC_RELAXED);
        t->errors = __atomic_load_n(&g_block->tools[i].errors, __ATOMIC_RELAXED);
        t->tool_ms = __atomic_load_n(&g_block->tools[i].tool_ms, __ATOMIC_RELAXED);
        out->tool_count++;
    }
}
