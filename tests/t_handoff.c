#include "test.h"
#include "cJSON.h"
#include "events.h"
#include "handoff.h"
#include "jobs.h"
#include "orchestrator.h"
#include "workspace.h"
#include "flow.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * What one agent writes has to reach the next one, whole.
 *
 * Every reader had a small buffer of its own and dropped the rest without
 * saying so. A reviewer was given 8 KB of a longer article and complained about
 * the ending; three reviewers shared the same 8 KB; and a marker on the last
 * line of a long text was not seen, so the graph stopped.
 *
 * Workers stand in for the agents. Each prints a long text with a line at its
 * start and one at its end, and what arrives is checked for both.
 */

static char g_dir[] = "/tmp/pixelgo_handoff_XXXXXX";
static workspace_t ws;
static flow_graph_t g;

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static char *all(const char *path, size_t *size) {
    char *t = handoff_read(path, 8u * 1024 * 1024, size);
    return t ? t : calloc(1, 1);
}

/* Prints `kb` KB between "<id> BEGINS" and `last`, and keeps what it was given. */
static void worker(const char *id, int kb, const char *last) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.type = AGENT_TYPE_WORKER;
    a.limits.timeout_seconds = 20;

    char path[256], script[1024];
    snprintf(path, sizeof(path), "%s/%s.sh", g_dir, id);
    snprintf(script, sizeof(script),
             "cp '%s/workspaces/w/agents/%s/_input.txt' '%s/%s.got' 2>/dev/null\n"
             "{ echo '%s BEGINS'; i=0; while [ $i -lt %d ]; do "
             "printf '%%01023d\\n' 0; i=$((i+1)); done; echo '%s'; } "
             "> '%s/workspaces/w/agents/%s/_output.txt'\n",
             g_dir, id, g_dir, id, id, kb, last, g_dir, id);
    put(path, script);
    snprintf(a.cfg.worker.command, sizeof(a.cfg.worker.command), "/bin/sh");
    snprintf(a.cfg.worker.args[0], MAX_STR, "%s", path);
    a.cfg.worker.argc = 1;
    if (!workspace_add_agent(&ws, &a)) ok("the worker was added", 0);
}

static void start(const char *flow) {
    if (system("rm -rf workspaces *.sh *.got") != 0) {}
    memset(&ws, 0, sizeof(ws));
    ok("a workspace", workspace_create(&ws, "w", "workspaces"));
    put("t.flow", flow);
    ok("the graph loads", flow_load(&g, "t.flow"));
}

static void test_a_long_text_arrives(void) {
    section("a text of 20 KB arrives whole, and so does its last line");
    start("entry a\nnode a\nnode b\nedge a -> b when THE_END\nedge b -> END\n");
    worker("a", 20, "THE_END");
    worker("b", 1, "done");
    eq_int("the marker at its end is seen", orchestrator_run(&ws, &g, "t"), 0);
    size_t size = 0;
    char *got = all("b.got", &size);
    ok("its start is there", strstr(got, "a BEGINS") != NULL);
    ok("its end too", strstr(got, "THE_END") != NULL);
    ok("and nobody says it was cut", strstr(got, "is cut here") == NULL);
    free(got);
}

static void test_each_has_its_own_room(void) {
    section("three reviewers are all heard to the end");
    start("entry w1\nnode w1\nnode r1\nnode r2\nnode r3\nnode m\n"
          "edge w1 -> r1\nedge w1 -> r2\nedge w1 -> r3\n"
          "edge r1 -> m\nedge r2 -> m\nedge r3 -> m\nedge m -> END\n");
    worker("w1", 1, "x");
    worker("r1", 20, "R1_LAST");
    worker("r2", 20, "R2_LAST");
    worker("r3", 20, "R3_LAST");
    worker("m", 1, "done");
    eq_int("the graph runs", orchestrator_run(&ws, &g, "t"), 0);
    char *got = all("m.got", NULL);
    ok("the first", strstr(got, "R1_LAST") != NULL);
    ok("the second", strstr(got, "R2_LAST") != NULL);
    ok("the third", strstr(got, "R3_LAST") != NULL);
    ok("each under its name", strstr(got, "--- Result from 'r3' ---") != NULL);
    free(got);
}

static void test_a_cut_is_said(void) {
    section("a text that is too long is cut, and says so");
    start("entry a\nnode a\nnode b\nedge a -> b when THE_END\nedge b -> END\n");
    worker("a", 100, "THE_END");
    worker("b", 1, "done");
    setenv("PIXELGO_EVENTS_FILE", "events.log", 1);
    events_open_from_env();
    eq_int("the marker is still seen", orchestrator_run(&ws, &g, "t"), 0);
    events_close();
    unsetenv("PIXELGO_EVENTS_FILE");

    size_t size = 0;
    char *got = all("b.got", &size);
    ok("the reader is told where it stops", strstr(got, "The text of 'a' is cut here") != NULL);
    ok("and how much there was", strstr(got, "first 32768 of its 102417 bytes") != NULL);
    ok("the limit is kept", size < HANDOFF_MAX + 200);
    free(got);
    got = all("events.log", NULL);
    ok("the live log shows it", strstr(got, "\"handoff_cut\"") && strstr(got, "\"passed\":32768,\"total\":102417"));
    free(got);
}

static int wait_job(const char *id, job_t *job) {
    for (int i = 0; i < 1000; i++) {
        if (job_get(id, job) && job->status != JOB_RUNNING) return 1;
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        usleep(20 * 1000);
    }
    return 0;
}

/* The text of a node in a finished job, and whether it is marked as cut. */
static cJSON *node_of(const cJSON *result, const char *id) {
    cJSON *n = NULL;
    cJSON_ArrayForEach(n, cJSON_GetObjectItemCaseSensitive(result, "nodes"))
        if (strcmp(cJSON_GetObjectItemCaseSensitive(n, "node")->valuestring, id) == 0) return n;
    return NULL;
}

static void test_the_result_of_a_run(void) {
    section("the result of a run has the whole texts");
    static job_t job;
    char id[JOB_ID_LEN];
    start("entry a\nnode a\nnode b\nedge a -> b\nedge b -> END\n");
    worker("a", 30, "A_LAST");
    worker("b", 30, "say \"B_LAST\"");
    ok("the job starts", job_start_flow("w", "t.flow", "t", 0, id));
    ok("and ends well", wait_job(id, &job) && job.status == JOB_DONE);
    cJSON *r = cJSON_Parse(job.result);
    cJSON *n = node_of(r, "a");
    ok("the first text to its end", n && strstr(cJSON_GetObjectItemCaseSensitive(n, "output")->valuestring, "A_LAST"));
    ok("not marked as cut", n && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(n, "output_cut")));
    n = node_of(r, "b");
    ok("the second one, quotes included", n && strstr(cJSON_GetObjectItemCaseSensitive(n, "output")->valuestring, "say \"B_LAST\""));
    cJSON_Delete(r);

    /* One that would not fit used to cost the whole result, totals included. */
    start("entry a\nnode a\nnode b\nedge a -> b\nedge b -> END\n");
    worker("a", 900, "A_LAST");
    worker("b", 1, "B_LAST");
    ok("a huge one", job_start_flow("w", "t.flow", "t", 0, id) && wait_job(id, &job) && job.status == JOB_DONE);
    r = cJSON_Parse(job.result);
    n = node_of(r, "a");
    ok("is marked", n && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(n, "output_cut")));
    eq_int("with its real size", n ? (long)cJSON_GetObjectItemCaseSensitive(n, "output_bytes")->valuedouble : 0, 921616);
    n = node_of(r, "b");
    ok("and the other one is still whole", n && strstr(cJSON_GetObjectItemCaseSensitive(n, "output")->valuestring, "B_LAST"));
    ok("the totals are there", cJSON_GetObjectItemCaseSensitive(r, "total_cost_micro_usd") != NULL);
    cJSON_Delete(r);
}

static void test_the_pieces(void) {
    section("cutting never splits a character");
    char s[] = "ab\xC3\xA9\xE2\x82\xAC";   /* 2 + 2 + 3 bytes */
    char t[sizeof(s)];
    const int want[] = { 0, 1, 2, 2, 4, 4, 4, 7, 7 };
    for (size_t max = 0; max < 9; max++) {
        memcpy(t, s, sizeof(s));
        handoff_cut(t, max);
        eq_int("the length", (long)strlen(t), want[max]);
    }
    put("p.txt", s);
    size_t total = 0;
    char *r = handoff_read("p.txt", 5, &total);
    ok("the same when reading", r && strlen(r) == 4 && total == 7);
    free(r);
    ok("a file that is not there", handoff_read("nothing", 5, &total) == NULL && total == 0);

    text_t x = {0};
    for (int i = 0; i < 1000; i++) text_add(&x, "%d,", i);
    ok("a growing string", x.len == 3890 && strncmp(x.data + 3880, "7,998,999,", 10) == 0);
    free(x.data);
}

int main(void) {
    if (!mkdtemp(g_dir) || chdir(g_dir) != 0) { ok("a temporary directory", 0); return t_report("handoff"); }
    test_the_pieces();
    test_a_long_text_arrives();
    test_each_has_its_own_room();
    test_a_cut_is_said();
    test_the_result_of_a_run();
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
    if (chdir("/") != 0 || system(cmd) != 0) ok("could not clean up", 0);
    return t_report("handoff");
}
