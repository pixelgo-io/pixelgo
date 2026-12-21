#include "test.h"
#include "metrics.h"
#include "web_api.h"
#include "workspace.h"
#include "http_server.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>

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
    metrics_tool_call("agent-a", "t_read", 1, 12345ULL, 0);
    metrics_tool_call(NULL, "t_read", 0, 0, 0);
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

    metrics_tool_call("counter-a", "t_read", 1, 1001ULL, 0);
    metrics_tool_call("counter-a", "t_read", 1, 1002ULL, 0);
    metrics_tool_call("counter-a", "t_read", 0, 1003ULL, 0);   /* an error */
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
    metrics_tool_call("repeat-a", "t_read", 1, h, 0);
    metrics_tool_call("repeat-a", "t_read", 1, h, 0);
    metrics_tool_call("repeat-a", "t_read", 1, h, 0);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("the second and third are repeats",
           (int)(m.repeated_calls - before.repeated_calls), 2);

    /* A different input is a different call, however alike it looks. If this
       counted, every agent reading two files would look like a loop. */
    metrics_read(&before);
    metrics_tool_call("repeat-a", "read_file", 1,
                      metrics_call_hash("read_file", "{\"path\":\"b.txt\"}"), 0);
    metrics_read(&m);
    eq_int("a different input is not a repeat",
           (int)(m.repeated_calls - before.repeated_calls), 0);

    /* And a different tool with the same input is not one either. */
    metrics_read(&before);
    metrics_tool_call("repeat-a", "write_file", 1,
                      metrics_call_hash("write_file", "{\"path\":\"a.txt\"}"), 0);
    metrics_read(&m);
    eq_int("a different tool is not a repeat",
           (int)(m.repeated_calls - before.repeated_calls), 0);

    /* A hash of zero means the caller had nothing to hash. It must not count,
       or every such call would be a repeat of every other. */
    metrics_read(&before);
    metrics_tool_call("repeat-zero", "t_read", 1, 0, 0);
    metrics_tool_call("repeat-zero", "t_read", 1, 0, 0);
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

/* --- approvals --------------------------------------------------------- */

static void test_approvals(void) {
    section("waiting for a person is counted, including when nobody answers");

    metrics_snapshot_t before;
    metrics_read(&before);

    metrics_approval_wait("waiter", 1, 2500);   /* granted, took 2.5s  */
    metrics_approval_wait("waiter", 0, 60000);  /* refused after a minute */

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("both waits counted",
           (int)(m.approval_waits - before.approval_waits), 2);
    eq_int("one of them refused",
           (int)(m.approvals_denied - before.approvals_denied), 1);
    eq_int("the time waited",
           (int)(m.approval_wait_ms - before.approval_wait_ms), 62500);

    const metrics_agent_t *a = find_agent(&m, "waiter");
    ok("the agent has its own line", a != NULL);
    if (a) {
        eq_int("its waits", (int)a->approval_waits, 2);
        eq_int("its denials", (int)a->approvals_denied, 1);
        eq_int("its waiting time", (int)a->approval_wait_ms, 62500);
    }

    /*
     * A wait is not a tool call. If these shared a counter, an agent stuck
     * waiting would look busy - which is the exact confusion this counter
     * exists to remove.
     */
    eq_int("a wait is not counted as a tool call",
           (int)(m.tool_calls - before.tool_calls), 0);
    eq_int("and its time is not tool time",
           (int)(m.tool_ms - before.tool_ms), 0);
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
        metrics_tool_call("forked-agent", "t_read", 1, 7777ULL, 0);
        metrics_tool_call("forked-agent", "t_read", 0, 7778ULL, 0);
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
                metrics_tool_call("busy", "t_read", 1, (unsigned long long)(j + 1), 0);
            _exit(0);
        }
    }
    for (int i = 0; i < kids; i++) wait(NULL);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("every increment arrived",
           (int)(m.tool_calls - before.tool_calls), kids * each);
}


/* --- the per-tool breakdown ------------------------------------------- */

static const metrics_tool_t *find_tool(metrics_snapshot_t *m, const char *name) {
    for (int i = 0; i < m->tool_count; i++)
        if (strcmp(m->tools[i].name, name) == 0) return &m->tools[i];
    return NULL;
}

static void test_per_tool(void) {
    section("calls are counted by tool as well as by agent");

    metrics_tool_call("tooler", "alpha_tool", 1, 2001ULL, 0);
    metrics_tool_call("tooler", "alpha_tool", 0, 2002ULL, 0);
    metrics_tool_call("tooler", "beta_tool", 1, 2003ULL, 0);

    metrics_snapshot_t m;
    metrics_read(&m);

    const metrics_tool_t *a = find_tool(&m, "alpha_tool");
    const metrics_tool_t *b = find_tool(&m, "beta_tool");
    ok("the first tool has a row", a != NULL);
    ok("the second tool has its own row", b != NULL);
    if (a) {
        eq_int("its calls", (int)a->calls, 2);
        eq_int("its errors", (int)a->errors, 1);
    }
    if (b) {
        eq_int("the other tool's calls", (int)b->calls, 1);
        eq_int("and no errors of its own", (int)b->errors, 0);
    }

    /* The two views must agree on the same calls: an agent's three calls are
       the same three calls the tool table saw. */
    const metrics_agent_t *ag = find_agent(&m, "tooler");
    ok("the agent has a row too", ag != NULL);
    if (ag && a && b)
        eq_int("agent total equals the sum over its tools",
               (int)ag->tool_calls, (int)(a->calls + b->calls));
}

/*
 * A call with no tool name still happens. It must count in the totals and in
 * the agent's line, and simply get no tool row - rather than being dropped, or
 * creating a row named "".
 */
static void test_a_nameless_call_still_counts(void) {
    section("a call with no tool name counts, and makes no row");

    metrics_snapshot_t before;
    metrics_read(&before);
    int tools_before = before.tool_count;

    metrics_tool_call("nameless", NULL, 1, 3001ULL, 0);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("the call is in the totals",
           (int)(m.tool_calls - before.tool_calls), 1);
    eq_int("no tool row was created", m.tool_count, tools_before);
    ok("and no row is named empty", find_tool(&m, "") == NULL);

    const metrics_agent_t *a = find_agent(&m, "nameless");
    ok("the agent still got its line", a != NULL);
}

/* --- durations --------------------------------------------------------- */

static void test_durations(void) {
    section("time spent in a call lands in all three places");

    metrics_snapshot_t before;
    metrics_read(&before);

    metrics_tool_call("timed", "slow_tool", 1, 4001ULL, 120);
    metrics_tool_call("timed", "slow_tool", 1, 4002ULL, 80);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("the total", (int)(m.tool_ms - before.tool_ms), 200);

    const metrics_agent_t *a = find_agent(&m, "timed");
    ok("the agent's row exists", a != NULL);
    if (a) eq_int("the agent's time", (int)a->tool_ms, 200);

    const metrics_tool_t *t = find_tool(&m, "slow_tool");
    ok("the tool's row exists", t != NULL);
    if (t) eq_int("the tool's time", (int)t->tool_ms, 200);

    /*
     * A negative duration means the two clock readings came back out of order.
     * It must not be subtracted: a total that can go down is worse than one
     * that is occasionally short, because a watcher differencing two snapshots
     * would read it as a rate below zero.
     */
    metrics_read(&before);
    metrics_tool_call("timed", "slow_tool", 1, 4003ULL, -500);
    metrics_read(&m);
    eq_int("a negative duration adds nothing",
           (int)(m.tool_ms - before.tool_ms), 0);
    ok("and the total did not go down", m.tool_ms >= before.tool_ms);

    /* The call itself still counts - only its duration was unusable. */
    eq_int("but the call was still counted",
           (int)(m.tool_calls - before.tool_calls), 1);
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
        metrics_tool_call(id, "t_read", 1, (unsigned long long)(100000 + i), 0);
    }

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("every call is in the totals",
           (int)(m.tool_calls - before.tool_calls), METRICS_MAX_AGENTS + 5);
    ok("the breakdown is capped", m.agent_count <= METRICS_MAX_AGENTS);
    ok("and the drops are counted", m.agents_dropped > before.agents_dropped);
}

/*
 * The tool table is fixed for the same reason the agent one is. Past it, calls
 * keep counting in the totals and lose their per-tool line, and the route has
 * to say how many were dropped.
 */
static void test_a_full_tool_table_says_so(void) {
    section("past the tool slots: totals stay right and the drop is reported");

    metrics_snapshot_t before;
    metrics_read(&before);

    char name[64];
    for (int i = 0; i < METRICS_MAX_TOOLS + 5; i++) {
        snprintf(name, sizeof(name), "flood_tool_%d", i);
        metrics_tool_call("tool-flooder", name, 1, (unsigned long long)(200000 + i), 0);
    }

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("every call is in the totals",
           (int)(m.tool_calls - before.tool_calls), METRICS_MAX_TOOLS + 5);
    ok("the tool breakdown is capped", m.tool_count <= METRICS_MAX_TOOLS);
    ok("and the drops are counted", m.tools_dropped > before.tools_dropped);
}

/* --- the route --------------------------------------------------------- */

static http_res_t call_get(const char *path) {
    http_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.method, sizeof(req.method), "GET");

    /* Split path from query, the way the real parser does: the router matches
       on the path alone, and a handler reading ?ws= reads req.query. Passing
       the whole string as the path is how this test first answered 404. */
    const char *q = strchr(path, '?');
    if (q) {
        size_t plen = (size_t)(q - path);
        if (plen >= sizeof(req.path)) plen = sizeof(req.path) - 1;
        memcpy(req.path, path, plen);
        req.path[plen] = 0;
        snprintf(req.query, sizeof(req.query), "%s", q + 1);
    } else {
        snprintf(req.path, sizeof(req.path), "%s", path);
    }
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

        ok("tool_ms is in the totals",
           cJSON_IsNumber(cJSON_GetObjectItem(tot, "tool_ms")));
        ok("approval_waits is in the totals",
           cJSON_IsNumber(cJSON_GetObjectItem(tot, "approval_waits")));
        ok("approvals_denied is in the totals",
           cJSON_IsNumber(cJSON_GetObjectItem(tot, "approvals_denied")));
        ok("approval_wait_ms is in the totals",
           cJSON_IsNumber(cJSON_GetObjectItem(tot, "approval_wait_ms")));

        ok("agents is an array", cJSON_IsArray(cJSON_GetObjectItem(j, "agents")));
        ok("tools is an array", cJSON_IsArray(cJSON_GetObjectItem(j, "tools")));
        ok("tool_slots is reported",
           cJSON_IsNumber(cJSON_GetObjectItem(j, "tool_slots")));
        ok("tools_dropped is reported",
           cJSON_IsNumber(cJSON_GetObjectItem(j, "tools_dropped")));
        ok("the tool array is capped",
           cJSON_GetArraySize(cJSON_GetObjectItem(j, "tools")) <= METRICS_MAX_TOOLS);

        /* Without ?ws=, usage is null rather than absent or empty: "you did
           not ask" has to be distinguishable from "there is none". */
        ok("usage is present and null without a workspace",
           cJSON_HasObjectItem(j, "usage") &&
           cJSON_IsNull(cJSON_GetObjectItem(j, "usage")));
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

    metrics_tool_call("ev\"il\\id", "t_read", 1, 424242ULL, 0);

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

    metrics_tool_call("late", "t_read", 1, 99ULL, 0);
    metrics_sandbox_refusal("late");
    ok("a late increment does nothing and does not crash", 1);

    metrics_snapshot_t m;
    metrics_read(&m);
    eq_int("and the snapshot is disabled again", m.enabled, 0);
}


/* --- usage through the route ------------------------------------------ */

/*
 * The acceptance criterion this file exists to check: what ai_loop wrote to
 * <agent_dir>/_usage.json is readable by something that is not the
 * orchestrator.
 *
 * Built on disk rather than mocked, because the thing being tested is the
 * reading of a real file in a real workspace - a mock would test the mock.
 */
#define WS_NAME "t_metrics_ws"
#define WS_DIR  "workspaces/" WS_NAME

static int write_file_at(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fputs(content, f);
    fclose(f);
    return 1;
}

static int make_usage_workspace(void) {
    if (mkdir("workspaces", 0755) != 0 && errno != EEXIST) return 0;
    if (mkdir(WS_DIR, 0755) != 0 && errno != EEXIST) return 0;
    if (mkdir(WS_DIR "/agents", 0755) != 0 && errno != EEXIST) return 0;
    if (mkdir(WS_DIR "/agents/spender", 0755) != 0 && errno != EEXIST) return 0;
    if (mkdir(WS_DIR "/agents/idle", 0755) != 0 && errno != EEXIST) return 0;

    /* One line per literal, so no newline escape ends up glued to the start of
       a word - tests/check_language.sh reads the source as prose and would
       otherwise report "nname" and "ntype" as unknown words. */
    if (!write_file_at(WS_DIR "/workspace.conf",
        "[workspace]\n"
        "name=" WS_NAME "\n"
        "\n"
        "[agent]\n"
        "id=spender\n"
        "type=ai\n"
        "dir=" WS_DIR "/agents/spender\n"
        "provider=anthropic\n"
        "model=claude-sonnet-4-5\n"
        "system_prompt=x\n"
        "tools=read_file\n"
        "allowlist=\n"
        "\n"
        "[agent]\n"
        "id=idle\n"
        "type=ai\n"
        "dir=" WS_DIR "/agents/idle\n"
        "provider=anthropic\n"
        "model=claude-sonnet-4-5\n"
        "system_prompt=x\n"
        "tools=read_file\n"
        "allowlist=\n"))
        return 0;

    /* Only one of the two agents has run. The other must be visible as
       "has not run", not as an agent that cost nothing. */
    if (!write_file_at(WS_DIR "/agents/spender/_usage.json",
        "{\"input_tokens\":1200,\"output_tokens\":340,"
        "\"cache_write_tokens\":10,\"cache_read_tokens\":900,"
        "\"cost_micro_usd\":4321,"
        "\"model\":\"claude-sonnet-4-5\",\"provider\":\"anthropic\"}"))
        return 0;
    return 1;
}

static void remove_usage_workspace(void) {
    unlink(WS_DIR "/agents/spender/_usage.json");
    rmdir(WS_DIR "/agents/spender");
    rmdir(WS_DIR "/agents/idle");
    rmdir(WS_DIR "/agents");
    unlink(WS_DIR "/workspace.conf");
    rmdir(WS_DIR);
}

static void test_usage_is_reachable(void) {
    section("usage on disk is readable through the route");

    if (!make_usage_workspace()) {
        ok("could not build the test workspace - skipped", 1);
        return;
    }

    http_res_t r = call_get("/api/metrics?ws=" WS_NAME);
    eq_int("status 200", r.status, 200);

    cJSON *j = r.body ? cJSON_Parse(r.body) : NULL;
    ok("the body is JSON", j != NULL);
    if (j) {
        cJSON *u = cJSON_GetObjectItem(j, "usage");
        ok("usage is an object when a workspace is named", cJSON_IsObject(u));

        if (cJSON_IsObject(u)) {
            cJSON *err = cJSON_GetObjectItem(u, "error");
            ok("and it is not an error", err == NULL);

            eq_int("one agent reported",
                   (int)cJSON_GetObjectItem(u, "agents_reporting")->valuedouble, 1);
            /* The other agent exists and has not run. The two numbers differing
               is the point: it says one agent has not run, which is not the
               same as one that ran for free. */
            eq_int("two agents in the workspace",
                   (int)cJSON_GetObjectItem(u, "agents_in_workspace")->valuedouble, 2);

            cJSON *tot = cJSON_GetObjectItem(u, "totals");
            ok("there are usage totals", cJSON_IsObject(tot));
            if (cJSON_IsObject(tot)) {
                eq_int("input tokens",
                       (int)cJSON_GetObjectItem(tot, "input_tokens")->valuedouble, 1200);
                eq_int("output tokens",
                       (int)cJSON_GetObjectItem(tot, "output_tokens")->valuedouble, 340);
                /* Cache tokens are separate from input_tokens on purpose:
                   they are priced differently, so folding them in would
                   misprice every cached request. */
                eq_int("cache read tokens, counted apart from input",
                       (int)cJSON_GetObjectItem(tot, "cache_read_tokens")->valuedouble,
                       900);
                eq_int("cost in micro-dollars",
                       (int)cJSON_GetObjectItem(tot, "cost_micro_usd")->valuedouble,
                       4321);
            }

            cJSON *per = cJSON_GetObjectItem(u, "agents");
            ok("the per-agent usage array exists", cJSON_IsArray(per));
            eq_int("with one entry", cJSON_GetArraySize(per), 1);
            if (cJSON_GetArraySize(per) == 1) {
                cJSON *e = cJSON_GetArrayItem(per, 0);
                cJSON *id = cJSON_GetObjectItem(e, "id");
                cJSON *model = cJSON_GetObjectItem(e, "model");
                ok("naming the agent that ran",
                   cJSON_IsString(id) && strcmp(id->valuestring, "spender") == 0);
                ok("and the model it ran on",
                   cJSON_IsString(model) &&
                   strcmp(model->valuestring, "claude-sonnet-4-5") == 0);
            }
        }
        cJSON_Delete(j);
    }
    if (r.body_is_heap && r.body) free(r.body);

    /*
     * A workspace that is not there must not fail the whole route: the
     * counters are still valid and a watcher still wants them.
     */
    http_res_t r2 = call_get("/api/metrics?ws=no_such_workspace_here");
    eq_int("a missing workspace still answers 200", r2.status, 200);
    cJSON *j2 = r2.body ? cJSON_Parse(r2.body) : NULL;
    if (j2) {
        cJSON *u2 = cJSON_GetObjectItem(j2, "usage");
        ok("usage says what went wrong",
           cJSON_IsObject(u2) &&
           cJSON_IsString(cJSON_GetObjectItem(u2, "error")));
        ok("and the counters are still there",
           cJSON_IsObject(cJSON_GetObjectItem(j2, "totals")));
        cJSON_Delete(j2);
    }
    if (r2.body_is_heap && r2.body) free(r2.body);

    remove_usage_workspace();
}


/*
 * The cap, measured rather than computed.
 *
 * The criterion is a response that cannot exceed its declared maximum whatever
 * has happened - the /api/history collision not repeated (#44). The route's
 * comment does the arithmetic; this builds the worst case and reads the ruler,
 * because arithmetic in a comment is a claim and a measurement is a fact.
 *
 * Worst case means: both counter tables full with the longest ids they hold, a
 * workspace with MAX_AGENTS agents whose ids and model names are as long as
 * the fields allow, and every one of them with usage on disk.
 */
#define BIG_WS "t_metrics_big"
#define BIG_WS_DIR "workspaces/" BIG_WS

static void test_the_response_cannot_exceed_its_cap(void) {
    section("worst case: the response still fits inside its declared maximum");

    /* Fill the counter tables with ids at their full length. */
    char longid[METRICS_ID_MAX];
    memset(longid, 'a', sizeof(longid) - 1);
    longid[sizeof(longid) - 1] = 0;
    char longtool[METRICS_TOOL_NAME_MAX];
    memset(longtool, 'b', sizeof(longtool) - 1);
    longtool[sizeof(longtool) - 1] = 0;

    for (int i = 0; i < METRICS_MAX_AGENTS; i++) {
        longid[0] = (char)('A' + (i % 26));
        longid[1] = (char)('a' + (i / 26));
        longtool[0] = (char)('A' + (i % 26));
        longtool[1] = (char)('a' + (i / 26));
        metrics_tool_call(longid, longtool, 0, (unsigned long long)(900000 + i), 999999);
        metrics_sandbox_refusal(longid);
        metrics_approval_wait(longid, 0, 999999);
    }

    /* A workspace with the most agents it can hold, each with the longest id
       and model the fields allow, each with usage written. */
    char idbuf[MAX_STR], modelbuf[MAX_STR];
    memset(idbuf, 'i', sizeof(idbuf) - 1);
    idbuf[sizeof(idbuf) - 1] = 0;
    memset(modelbuf, 'm', sizeof(modelbuf) - 1);
    modelbuf[sizeof(modelbuf) - 1] = 0;

    int built = 1;
    if (mkdir("workspaces", 0755) != 0 && errno != EEXIST) built = 0;
    if (built && mkdir(BIG_WS_DIR, 0755) != 0 && errno != EEXIST) built = 0;
    if (built && mkdir(BIG_WS_DIR "/a", 0755) != 0 && errno != EEXIST) built = 0;

    FILE *conf = built ? fopen(BIG_WS_DIR "/workspace.conf", "w") : NULL;
    if (!conf) {
        ok("could not build the worst-case workspace - skipped", 1);
        return;
    }
    fprintf(conf, "[workspace]\n");
    fprintf(conf, "name=%s\n", BIG_WS);
    for (int i = 0; i < MAX_AGENTS; i++) {
        char dir[128];
        snprintf(dir, sizeof(dir), BIG_WS_DIR "/a/%d", i);
        mkdir(dir, 0755);

        idbuf[0] = (char)('A' + (i % 26));
        idbuf[1] = (char)('a' + (i / 26));

        fprintf(conf, "\n[agent]\n");
        fprintf(conf, "id=%s\n", idbuf);
        fprintf(conf, "type=ai\n");
        fprintf(conf, "dir=%s\n", dir);
        fprintf(conf, "provider=anthropic\n");
        fprintf(conf, "model=%s\n", modelbuf);
        fprintf(conf, "system_prompt=x\n");
        fprintf(conf, "tools=read_file\n");
        fprintf(conf, "allowlist=\n");

        char up[160];
        snprintf(up, sizeof(up), "%s/_usage.json", dir);
        FILE *uf = fopen(up, "w");
        if (uf) {
            /* Numbers as wide as they plausibly get, so the digits count too. */
            fprintf(uf, "{\"input_tokens\":999999999,\"output_tokens\":999999999,");
            fprintf(uf, "\"cache_write_tokens\":999999999,");
            fprintf(uf, "\"cache_read_tokens\":999999999,");
            fprintf(uf, "\"cost_micro_usd\":999999999,");
            fprintf(uf, "\"model\":\"%s\",\"provider\":\"anthropic\"}", modelbuf);
            fclose(uf);
        }
    }
    fclose(conf);

    http_res_t r = call_get("/api/metrics?ws=" BIG_WS);
    eq_int("the worst case still answers 200, not 500", r.status, 200);
    ok("and the body is valid JSON", r.body && cJSON_Parse(r.body) != NULL);

    /* The number here is the route table's declared maximum. If the cap in
       web_api.c changes, this has to change with it - deliberately, so that
       raising the cap is a decision somebody makes rather than a test that
       quietly stops meaning anything. */
    ok("the body fits inside the declared 65536", r.body_len <= 65536);

    if (r.body_len > 65536)
        printf("        (it was %zu bytes)\n", r.body_len);

    if (r.body_is_heap && r.body) free(r.body);

    for (int i = 0; i < MAX_AGENTS; i++) {
        char dir[160];
        snprintf(dir, sizeof(dir), BIG_WS_DIR "/a/%d/_usage.json", i);
        unlink(dir);
        snprintf(dir, sizeof(dir), BIG_WS_DIR "/a/%d", i);
        rmdir(dir);
    }
    unlink(BIG_WS_DIR "/workspace.conf");
    rmdir(BIG_WS_DIR "/a");
    rmdir(BIG_WS_DIR);
}

int main(void) {
    test_disabled_is_safe_and_says_so();
    test_counting();
    test_repeats();
    test_hash_is_stable();
    test_per_tool();
    test_a_nameless_call_still_counts();
    test_durations();
    test_approvals();
    test_counts_survive_a_fork();
    test_two_children_do_not_lose_counts();
    test_the_route();
    test_an_id_cannot_break_the_json();
    test_usage_is_reachable();
    /* Last, and on purpose: it fills the agent table, after which no later
       test can be given a row of its own to look at. */
    test_a_full_table_says_so();
    test_a_full_tool_table_says_so();
    test_the_response_cannot_exceed_its_cap();
    test_after_shutdown();
    return t_report("metrics");
}
