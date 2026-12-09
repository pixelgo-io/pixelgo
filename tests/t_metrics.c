#include "test.h"
#include "metrics.h"
#include "web_api.h"
#include "http_server.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

/*
 * The counters.
 *
 * What is actually being tested here is one claim: that a number incremented in
 * a process that pixelgo forked is readable by the process that answers the
 * route. Everything else in this file is arithmetic; that one is the design.
 * The server forks per connection, the connection child forks per job, and the
 * job child forks the agent - so a counter in the agent's heap would be
 * invisible to whoever asks for it, and the route would always answer zero
 * while a run burned money.
 *
 * Second claim, and the reason the `enabled` field exists: a process that never
 * initialised the counters must still work. "pixelgo run" one-shot has no
 * server and no mapping, and an increment there must do nothing rather than
 * crash.
 */

/* --- disabled ---------------------------------------------------------- */

/*
 * Run first, deliberately, and before any metrics_init in this binary: once the
 * mapping exists there is no way back, so the uninitialized case can only be
 * tested while it is still true.
 */
static void test_disabled_is_safe_and_says_so(void) {
    section("without the mapping: no crash, and a snapshot that admits it");

    /* None of these may crash. That is the assertion; reaching the next line
       is the pass. */
    metrics_tool_call("agent-a", 1, 12345ULL);
    metrics_tool_call(NULL, 0, 0);
    metrics_sandbox_refusal("agent-a");
    metrics_sandbox_refusal(NULL);
    ok("increments on an uninitialized block do nothing and do not crash", 1);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("enabled is 0", m.enabled, 0);
    eq_int("tool_calls is 0", (int)m.tool_calls, 0);
    eq_int("no agents", m.agent_count, 0);

    /* A zero that was never counted has to be distinguishable from a zero that
       was, or a watcher reads a quiet server and a broken one the same way. */
    metrics_read(NULL);
    ok("metrics_read(NULL) does not crash", 1);
}

/* --- counting ---------------------------------------------------------- */

static const metrics_agent_t *find_agent(metrics_snapshot_t *m, const char *id) {
    for (int i = 0; i < m->agent_count; i++)
        if (strcmp(m->agents[i].id, id) == 0) return &m->agents[i];
    return NULL;
}

static void test_counting(void) {
    section("a call, an error, a refusal and a repeat each move their counter");

    eq_int("the mapping was made", metrics_init(), 0);

    metrics_snapshot_t before;
    metrics_read(&before);
    ok("enabled after init", before.enabled == 1);

    metrics_tool_call("counter-a", 1, 1001ULL);
    metrics_tool_call("counter-a", 1, 1002ULL);
    metrics_tool_call("counter-a", 0, 1003ULL);   /* an error */
    metrics_sandbox_refusal("counter-a");

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("three calls counted", (int)(m.tool_calls - before.tool_calls), 3);
    eq_int("one of them an error", (int)(m.tool_errors - before.tool_errors), 1);
    eq_int("one refusal", (int)(m.sandbox_refusals - before.sandbox_refusals), 1);
    eq_int("no repeats yet", (int)(m.repeated_calls - before.repeated_calls), 0);

    /* Calling init twice must not re-zero the block. serve does it once, but a
       second call that wiped the counters would be a silent reset to zero -
       which reads as a server that has done no work, the one answer that is
       always wrong. */
    eq_int("a second init succeeds", metrics_init(), 0);
    metrics_snapshot_t again;
    metrics_read(&again);
    eq_int("and keeps the counts", (int)again.tool_calls, (int)m.tool_calls);

    const metrics_agent_t *a = find_agent(&m, "counter-a");
    ok("the agent has its own row", a != NULL);
    if (a) {
        eq_int("its calls", (int)a->tool_calls, 3);
        eq_int("its errors", (int)a->tool_errors, 1);
        eq_int("its refusals", (int)a->sandbox_refusals, 1);
    }
}

/*
 * The repeat count is the one counter with any substance, and the one that
 * catches the failure that costs most and shows least: an agent calling the
 * same tool with the same input until somebody notices the bill.
 */
static void test_repeats(void) {
    section("the same call again is a repeat; a different one is not");

    metrics_snapshot_t before;
    metrics_read(&before);

    unsigned long long h = metrics_call_hash("read_file", "{\"path\":\"a.txt\"}");
    metrics_tool_call("repeat-a", 1, h);
    metrics_tool_call("repeat-a", 1, h);
    metrics_tool_call("repeat-a", 1, h);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("the second and third are repeats",
           (int)(m.repeated_calls - before.repeated_calls), 2);

    /* A different input is a different call, however alike it looks. If this
       counted, every agent reading two files would look like a loop. */
    metrics_read(&before);
    metrics_tool_call("repeat-a", 1,
                      metrics_call_hash("read_file", "{\"path\":\"b.txt\"}"));
    metrics_read(&m);
    eq_int("a different input is not a repeat",
           (int)(m.repeated_calls - before.repeated_calls), 0);

    /* And a different tool with the same input is not one either. */
    metrics_read(&before);
    metrics_tool_call("repeat-a", 1,
                      metrics_call_hash("write_file", "{\"path\":\"a.txt\"}"));
    metrics_read(&m);
    eq_int("a different tool is not a repeat",
           (int)(m.repeated_calls - before.repeated_calls), 0);

    /* A hash of zero means the caller had nothing to hash. It must not count,
       or every such call would be a repeat of every other. */
    metrics_read(&before);
    metrics_tool_call("repeat-zero", 1, 0);
    metrics_tool_call("repeat-zero", 1, 0);
    metrics_read(&m);
    eq_int("a zero hash is never a repeat",
           (int)(m.repeated_calls - before.repeated_calls), 0);
}

static void test_hash_is_stable(void) {
    section("the hash depends on the name and the input, and on nothing else");

    unsigned long long a = metrics_call_hash("read_file", "{\"path\":\"x\"}");
    unsigned long long b = metrics_call_hash("read_file", "{\"path\":\"x\"}");
    ok("the same call hashes the same", a == b);
    ok("a different input differs",
       a != metrics_call_hash("read_file", "{\"path\":\"y\"}"));
    ok("a different tool differs",
       a != metrics_call_hash("list_dir", "{\"path\":\"x\"}"));
    /* NULL must not crash, and must not collide with an empty call either way
       round. */
    ok("NULL is handled", metrics_call_hash(NULL, NULL) != 0);
}

/* --- across a fork ----------------------------------------------------- */

/*
 * THE test in this file.
 *
 * pixelgo's work happens in forked children: the agent that calls the tools is
 * two forks away from the process that serves /api/metrics. If the mapping were
 * private, this would pass every other test in this file and report zero
 * forever on a real server.
 */
static void test_counts_survive_a_fork(void) {
    section("a child's counts are visible to the parent");

    metrics_snapshot_t before;
    metrics_read(&before);

    pid_t pid = fork();
    ok("fork succeeded", pid >= 0);
    if (pid == 0) {
        /* The child counts, exactly as an agent would, and exits without
           touching the parent's memory in any other way. */
        metrics_tool_call("forked-agent", 1, 7777ULL);
        metrics_tool_call("forked-agent", 0, 7778ULL);
        metrics_sandbox_refusal("forked-agent");
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    eq_int("the child exited cleanly", WIFEXITED(st) ? WEXITSTATUS(st) : -1, 0);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("the child's two calls are in the parent's totals",
           (int)(m.tool_calls - before.tool_calls), 2);
    eq_int("its error too", (int)(m.tool_errors - before.tool_errors), 1);
    eq_int("its refusal too",
           (int)(m.sandbox_refusals - before.sandbox_refusals), 1);

    const metrics_agent_t *a = find_agent(&m, "forked-agent");
    ok("an agent that only ever existed in the child has a row", a != NULL);
    if (a) eq_int("with its calls", (int)a->tool_calls, 2);
}

/*
 * Two children at once, both counting. The increments are atomic, so the total
 * is exact rather than approximately right - a counter that loses increments
 * under load is a counter that understates exactly when it matters.
 */
static void test_two_children_do_not_lose_counts(void) {
    section("concurrent children: the total is exact, not approximate");

    metrics_snapshot_t before;
    metrics_read(&before);

    const int kids = 4, each = 50;
    for (int i = 0; i < kids; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            for (int j = 0; j < each; j++)
                metrics_tool_call("busy", 1, (unsigned long long)(j + 1));
            _exit(0);
        }
    }
    for (int i = 0; i < kids; i++) wait(NULL);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("every increment arrived",
           (int)(m.tool_calls - before.tool_calls), kids * each);
}

/* --- the table being full ---------------------------------------------- */

/*
 * The per-agent table is fixed, because the mapping is sized before any fork
 * and cannot grow. Past it, calls still count in the totals and lose their
 * breakdown - and the route has to say so, or a breakdown that does not add up
 * looks like a bug in the counting rather than a documented limit.
 */
static void test_a_full_table_says_so(void) {
    section("past the agent slots: totals stay right and the drop is reported");

    metrics_snapshot_t before;
    metrics_read(&before);

    char id[32];
    for (int i = 0; i < METRICS_MAX_AGENTS + 5; i++) {
        snprintf(id, sizeof(id), "flood-%d", i);
        metrics_tool_call(id, 1, (unsigned long long)(100000 + i));
    }

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("every call is in the totals",
           (int)(m.tool_calls - before.tool_calls), METRICS_MAX_AGENTS + 5);
    ok("the breakdown is capped", m.agent_count <= METRICS_MAX_AGENTS);
    ok("and the drops are counted", m.agents_dropped > before.agents_dropped);
}

/* --- the route --------------------------------------------------------- */

static http_res_t call_get(const char *path) {
    http_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.method, sizeof(req.method), "GET");
    snprintf(req.path, sizeof(req.path), "%s", path);
    char *b = strdup("");
    req.body = b;
    req.body_len = 0;

    http_res_t res;
    memset(&res, 0, sizeof(res));
    web_handler(&req, &res);
    free(b);
    return res;
}

static void test_the_route(void) {
    section("GET /api/metrics answers with numbers a watcher can read");

    http_res_t r = call_get("/api/metrics");
    eq_int("status 200", r.status, 200);

    cJSON *j = r.body ? cJSON_Parse(r.body) : NULL;
    ok("the body is JSON", j != NULL);
    if (j) {
        cJSON *enabled = cJSON_GetObjectItem(j, "enabled");
        ok("enabled is a boolean", cJSON_IsBool(enabled));
        ok("and it is true here", cJSON_IsTrue(enabled));

        cJSON *tot = cJSON_GetObjectItem(j, "totals");
        ok("there is a totals object", cJSON_IsObject(tot));
        const char *fields[] = {"tool_calls", "tool_errors", "sandbox_refusals",
                               "repeated_calls"};
        for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
            cJSON *f = cJSON_GetObjectItem(tot, fields[i]);
            ok(fields[i], cJSON_IsNumber(f));
        }

        /* The counts from the tests above are in there, so the route is
           reading the same block the increments wrote to and not a fresh one. */
        cJSON *calls = cJSON_GetObjectItem(tot, "tool_calls");
        ok("the route reports the calls this binary made",
           cJSON_IsNumber(calls) && calls->valuedouble > 0);

        ok("agents is an array", cJSON_IsArray(cJSON_GetObjectItem(j, "agents")));
        ok("agent_slots is reported",
           cJSON_IsNumber(cJSON_GetObjectItem(j, "agent_slots")));
        ok("agents_dropped is reported",
           cJSON_IsNumber(cJSON_GetObjectItem(j, "agents_dropped")));

        /* The array cannot grow with the number of agents. That is the
           /api/history collision not repeated. */
        ok("the array is capped",
           cJSON_GetArraySize(cJSON_GetObjectItem(j, "agents")) <= METRICS_MAX_AGENTS);
        cJSON_Delete(j);
    }
    if (r.body_is_heap && r.body) free(r.body);
}

/*
 * An id is whatever somebody typed. Through snprintf, a quote in one would end
 * the JSON string early and the response would stop being JSON.
 */
static void test_an_id_cannot_break_the_json(void) {
    section("a quote in an agent id does not break the response");

    metrics_tool_call("ev\"il\\id", 1, 424242ULL);

    http_res_t r = call_get("/api/metrics");
    cJSON *j = r.body ? cJSON_Parse(r.body) : NULL;
    ok("still valid JSON with a quoted id present", j != NULL);
    if (j) {
        int found = 0;
        cJSON *arr = cJSON_GetObjectItem(j, "agents");
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, arr) {
            cJSON *id = cJSON_GetObjectItem(it, "id");
            if (cJSON_IsString(id) && strcmp(id->valuestring, "ev\"il\\id") == 0)
                found = 1;
        }
        ok("and the id survived unchanged", found);
        cJSON_Delete(j);
    }
    if (r.body_is_heap && r.body) free(r.body);
}

/*
 * After shutdown the counters are gone, and anything still holding the API has
 * to find a no-op rather than a freed mapping. A late increment from a child
 * that outlived the parent's shutdown is a segfault otherwise.
 */
static void test_after_shutdown(void) {
    section("after shutdown: increments are a no-op again");

    metrics_shutdown();
    metrics_shutdown();   /* twice: the second must not unmap what is gone */
    ok("shutdown twice does not crash", 1);

    metrics_tool_call("late", 1, 99ULL);
    metrics_sandbox_refusal("late");
    ok("a late increment does nothing and does not crash", 1);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("and the snapshot is disabled again", m.enabled, 0);
}

int main(void) {
    test_disabled_is_safe_and_says_so();
    test_counting();
    test_repeats();
    test_hash_is_stable();
    test_counts_survive_a_fork();
    test_two_children_do_not_lose_counts();
    test_the_route();
    test_an_id_cannot_break_the_json();
    /* Last, and on purpose: it fills the agent table, after which no later
       test can be given a row of its own to look at. */
    test_a_full_table_says_so();
    test_after_shutdown();
    return t_report("metrics");
}
