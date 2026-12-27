#include "test.h"
#include "cJSON.h"
#include "http_server.h"
#include "jobs.h"
#include "orchestrator.h"
#include "outcome.h"
#include "web_api.h"
#include "workspace.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

/*
 * What ran overnight, without knowing a single id.
 *
 * Every job route wanted an id, so the morning question - how many finished,
 * which did not, why, and what it all cost - had no answer. And a run that was
 * stopped by a limit must not look like one that broke.
 *
 * Real runs of workers for how a graph ends; written records for the rest.
 */

static cJSON *get(const char *query, int want_status) {
    http_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.method, sizeof(req.method), "GET");
    snprintf(req.path, sizeof(req.path), "/api/jobs");
    snprintf(req.query, sizeof(req.query), "%s", query);
    char body[] = "";
    req.body = body;
    http_res_t res;
    memset(&res, 0, sizeof(res));
    web_handler(&req, &res);
    if (res.status != want_status) printf("      %s: status %d\n", query, res.status);
    ok(query[0] ? query : "(no parameters)", res.status == want_status && res.body_len <= 131072);
    cJSON *j = cJSON_ParseWithLength(res.body, res.body_len);
    if (res.body_is_heap) free(res.body);
    return j;
}

static const char *text(const cJSON *o, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "(missing)";
}
static double number(const cJSON *o, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : -1;
}
static const cJSON *jobs_in(const cJSON *r) { return cJSON_GetObjectItemCaseSensitive(r, "jobs"); }
static const cJSON *summary(const cJSON *r) { return cJSON_GetObjectItemCaseSensitive(r, "summary"); }

static void record(const char *id, const char *status, int outcome, long long started_ms,
                   long cost, const char *error, const char *result) {
    char path[128];
    snprintf(path, sizeof(path), "jobs/%s.json", id);
    FILE *f = fopen(path, "w");
    if (!f) { ok("a record is written", 0); return; }
    fprintf(f, "{\"id\":\"%s\",\"status\":\"%s\",\"pid\":0,\"kind\":\"flow\",\"outcome\":%d,"
               "\"started_ms\":%lld,\"ended_ms\":%lld,\"cost_micro_usd\":%ld,\"ws\":\"w\","
               "\"name\":\"n.flow\",\"task\":\"t\",\"error\":\"%s\",\"result\":\"%s\"}",
            id, status, outcome, started_ms, started_ms + 1000, cost, error, result);
    fclose(f);
}

static void empty_jobs(void) {
    if (system("rm -rf jobs/* && mkdir -p jobs") != 0) ok("an empty directory", 0);
}

static void test_outcomes(void) {
    section("an outcome survives an exit code");
    for (int o = RUN_CUT; o <= RUN_OK; o++)
        eq_int(run_reason(o)[0] ? run_reason(o) : "(finished)", run_from_exit_code(run_exit_code(o)), o);
    const int other[] = { 1, 2, 3, 9, 10, 11, 18, 126, 127, 255 };
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++)
        eq_int("any other code is a failure", run_from_exit_code(other[i]), RUN_FAILED);
    ok("a limit stops", run_stopped(RUN_STOPPED_BY_BUDGET) && run_stopped(RUN_STOPPED_BY_SHUTDOWN));
    ok("the rest does not", !run_stopped(RUN_OK) && !run_stopped(RUN_FAILED) && !run_stopped(RUN_CUT));
}

static void test_the_list(void) {
    section("the list and its totals");
    empty_jobs();
    cJSON *r = get("", 200);
    ok("nothing ran: an empty list", cJSON_IsArray(jobs_in(r)) && cJSON_GetArraySize(jobs_in(r)) == 0);
    cJSON_Delete(r);

    long long now = (long long)time(NULL) * 1000;
    record("a1", "done", 0, now - 7200000, 100, "", "ok");
    record("a2", "failed", RUN_STOPPED_BY_BUDGET, now - 3600000, 200, "w: stopped by the budget", "");
    record("a3", "failed", RUN_FAILED, now - 1800000, 300, "w: broke", "");
    record("a4", "running", 0, now - 60000, 0, "", "");
    record("a5", "failed", RUN_CUT, now - 30000, 400, "w: cut", "");
    /* an answer that looks like the fields of a record */
    record("a6", "done", 0, now - 10000, 500, "", "\\\",\\\"result\\\":\\\"x\\\",\\\"status\\\":\\\"failed");

    r = get("", 200);
    const char *order[] = { "a6", "a5", "a4", "a3", "a2", "a1" };
    const char *status[] = { "done", "failed", "running", "failed", "stopped", "done" };
    const char *reason[] = { "", "output_limit", "", "error", "budget", "" };
    eq_int("all of them", cJSON_GetArraySize(jobs_in(r)), 6);
    for (int i = 0; i < 6; i++) {
        const cJSON *j = cJSON_GetArrayItem(jobs_in(r), i);
        eq_str("newest first", text(j, "id"), order[i]);
        eq_str("  its status", text(j, "status"), status[i]);
        eq_str("  its reason", text(j, "reason"), reason[i]);
    }
    eq_int("done", (long)number(summary(r), "done"), 2);
    eq_int("stopped", (long)number(summary(r), "stopped"), 1);
    eq_int("failed", (long)number(summary(r), "failed"), 2);
    eq_int("running", (long)number(summary(r), "running"), 1);
    eq_int("the cost of all", (long)number(summary(r), "total_cost_micro_usd"), 1500);
    cJSON_Delete(r);

    section("a part of it");
    char q[128];
    snprintf(q, sizeof(q), "since=%lld", now / 1000 - 2000);
    r = get(q, 200);
    eq_int("what started since then", cJSON_GetArraySize(jobs_in(r)), 4);
    eq_int("  and its cost", (long)number(summary(r), "total_cost_micro_usd"), 1200);
    cJSON_Delete(r);
    r = get("kind=chat", 200);
    eq_int("no chats here", cJSON_GetArraySize(jobs_in(r)), 0);
    cJSON_Delete(r);
    const char *bad[] = { "since=x", "since=-1", "limit=0", "limit=101", "limit=x", "kind=x", "before=x" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) cJSON_Delete(get(bad[i], 400));
}

static void test_pages(void) {
    section("many jobs, page by page");
    empty_jobs();
    char id[32], error[600];
    memset(error, '<', sizeof(error) - 1);
    error[500] = 0;
    for (int i = 0; i < 1000; i++) {
        snprintf(id, sizeof(id), "j%04d", i);
        record(id, "failed", RUN_FAILED, 1700000000000LL + i / 3, 1, error, "");   /* three at a time */
    }
    char next[128] = "", last[32] = "j9999", query[160];
    int seen = 0, pages = 0, in_order = 1;
    do {
        snprintf(query, sizeof(query), "limit=100%s%s", next[0] ? "&before=" : "", next);
        cJSON *r = get(query, 200);
        const cJSON *j = NULL;
        cJSON_ArrayForEach(j, jobs_in(r)) {
            if (strcmp(text(j, "id"), last) >= 0) in_order = 0;
            snprintf(last, sizeof(last), "%s", text(j, "id"));
            seen++;
        }
        if (++pages == 1) eq_int("every page has the totals of all", (long)number(summary(r), "failed"), 1000);
        snprintf(next, sizeof(next), "%s", text(r, "next"));
        /* the place where a page ended does not depend on the job being there */
        if (pages == 2) { snprintf(query, sizeof(query), "jobs/%s.json", last); remove(query); }
        cJSON_Delete(r);
    } while (next[0] && pages < 50);
    eq_int("each exactly once", seen, 1000);
    ok("and in order", in_order);

    section("the answer keeps its maximum size");
    empty_jobs();
    char big[6 * 511 + 1] = "";
    for (int i = 0; i < 511; i++) strcat(big, "\\u0001");   /* six bytes for one, again on the way out */
    for (int i = 0; i < 100; i++) {
        snprintf(id, sizeof(id), "b%03d", i);
        record(id, "failed", RUN_FAILED, 1700000000000LL + i, 1, big, "");
    }
    cJSON *r = get("limit=100", 200);
    ok("fewer on the page, and a next one", cJSON_GetArraySize(jobs_in(r)) < 100 &&
       cJSON_GetArraySize(jobs_in(r)) > 10 && text(r, "next")[0]);
    eq_int("counted all the same", (long)number(summary(r), "failed"), 100);
    cJSON_Delete(r);
}

static void test_keeping(void) {
    section("how long a record is kept");
    empty_jobs();
    record("old", "done", 0, 1, 0, "", "");
    record("new", "done", 0, 2, 0, "", "");
    struct utimbuf t = { time(NULL) - 15 * 24 * 3600, time(NULL) - 15 * 24 * 3600 };
    utime("jobs/old.json", &t);
    t.actime = t.modtime = time(NULL) - 13 * 24 * 3600;
    utime("jobs/new.json", &t);
    jobs_cleanup(JOBS_KEEP_SECONDS);
    ok("15 days: gone", access("jobs/old.json", F_OK) != 0);
    ok("13 days: still there", access("jobs/new.json", F_OK) == 0);
}

static workspace_t ws;

static void worker(const char *id, const char *script, long timeout) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.type = AGENT_TYPE_WORKER;
    snprintf(a.cfg.worker.command, sizeof(a.cfg.worker.command), "/bin/sh");
    snprintf(a.cfg.worker.args[0], MAX_STR, "-c");
    snprintf(a.cfg.worker.args[1], MAX_STR, "%s", script);
    a.cfg.worker.argc = 2;
    a.limits.timeout_seconds = timeout;
    ok(id, workspace_add_agent(&ws, &a));
}

/* Runs the graph and returns its entry in the list. The caller deletes `*whole`. */
static const cJSON *run(const char *flow, cJSON **whole) {
    empty_jobs();
    FILE *f = fopen("t.flow", "w");
    if (f) { fputs(flow, f); fclose(f); }
    char id[JOB_ID_LEN];
    ok("the job starts", job_start_flow("w", "t.flow", "Write about \xC8\x98tefan", 0, id));
    for (int i = 0; i < 1000; i++) {
        *whole = NULL;
        int n = 0;
        job_info_t *l = jobs_list(&n);
        int over = n == 1 && l[0].status != JOB_RUNNING;
        free(l);
        if (over) break;
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        usleep(20 * 1000);
    }
    *whole = get("", 200);
    return cJSON_GetArrayItem(jobs_in(*whole), 0);
}

static void test_real_runs(void) {
    ok("a workspace", workspace_create(&ws, "w", "workspaces"));
    worker("good", "echo fine", 10);
    worker("bad", "exit 12", 10);   /* the code an agent uses for its budget */
    worker("slow", "sleep 30", 1);
    worker("crash", "kill -9 $$", 10);
    cJSON *w;

    section("a run that finished");
    const cJSON *j = run("entry good\nnode good\nedge good -> END\n", &w);
    eq_str("status", text(j, "status"), "done");
    eq_str("the graph", text(j, "name"), "t.flow");
    eq_str("the workspace", text(j, "ws"), "w");
    eq_str("the task", text(j, "task"), "Write about \xC8\x98tefan");
    ok("the times", number(j, "started_ms") > 1.7e12 && number(j, "ended_ms") >= number(j, "started_ms"));
    cJSON_Delete(w);

    section("one that failed");
    j = run("entry bad\nnode bad\nedge bad -> END\n", &w);
    eq_str("status", text(j, "status"), "failed");
    eq_str("why", text(j, "error"), "bad: the command ended with exit code 12");
    cJSON_Delete(w);
    j = run("entry crash\nnode crash\nedge crash -> END\n", &w);
    eq_str("a crash too", text(j, "error"), "crash: its process was killed or crashed");
    cJSON_Delete(w);
    j = run("entry good\nnode good\nedge good -> END when NEVER\n", &w);
    eq_str("and a missing marker", text(j, "error"), "good: wrote none of the expected markers");
    cJSON_Delete(w);

    section("one that was stopped");
    j = run("entry slow\nnode slow\nedge slow -> END\n", &w);
    eq_str("status", text(j, "status"), "stopped");
    eq_str("reason", text(j, "reason"), "time");
    eq_str("why", text(j, "error"), "slow: stopped by its time limit of 1 seconds");
    cJSON_Delete(w);
    j = run("entry good\nnode good\nedge good -> good\n", &w);
    eq_str("a loop that never closes", text(j, "status"), "stopped");
    eq_str("  by the number of steps", text(j, "reason"), "steps");
    cJSON_Delete(w);
}

int main(void) {
    char dir[] = "/tmp/pixelgo_list_XXXXXX";
    if (!mkdtemp(dir) || chdir(dir) != 0 || mkdir("jobs", 0755) != 0) {
        ok("a temporary directory", 0);
        return t_report("job_list");
    }
    test_outcomes();
    test_the_list();
    test_pages();
    test_keeping();
    test_real_runs();
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (chdir("/") != 0 || system(cmd) != 0) ok("could not clean up", 0);
    return t_report("job_list");
}
