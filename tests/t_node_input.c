#include "test.h"
#include "orchestrator.h"
#include "workspace.h"
#include "flow.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * What a node is told when the graph reaches it.
 *
 * Two mistakes are guarded here. A message left on disk by one run was read by
 * the next, so the second article opened with the first one's text in it. And
 * every node after the first was given a placeholder instead of the task.
 *
 * The runs below use workers, so nothing here needs a model.
 */

#define BASE "t_node_input_dir"

static int there(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static const char *get(const char *path) {
    static char buf[512];
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) { buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0; fclose(f); }
    return buf;
}

static void clean(void) {
    if (system("rm -rf " BASE) != 0) ok("could not clean up", 0);
}

/* A worker that notes the message it was given and answers with `answer`. */
static void add_worker(workspace_t *ws, const char *id, const char *answer) {
    agent_t *a = &ws->agents[ws->agent_count++];
    snprintf(a->id, sizeof(a->id), "%s", id);
    snprintf(a->dir, sizeof(a->dir), BASE "/%s", id);
    mkdir(a->dir, 0755);
    a->type = AGENT_TYPE_WORKER;
    a->limits.timeout_seconds = 10;
    snprintf(a->cfg.worker.command, sizeof(a->cfg.worker.command), "/bin/sh");
    snprintf(a->cfg.worker.args[0], MAX_STR, "-c");
    snprintf(a->cfg.worker.args[1], MAX_STR,
             "cat _input.txt > seen 2>/dev/null; echo %s > _output.txt", answer);
    a->cfg.worker.argc = 2;
}

static void add_edge(flow_graph_t *g, const char *from, const char *to) {
    flow_edge_t *e = &g->edges[g->edge_count++];
    snprintf(e->from, sizeof(e->from), "%s", from);
    snprintf(e->to, sizeof(e->to), "%s", to);
}

static void test_messages_do_not_outlive_the_run(void) {
    section("a message reaches one visit and nothing after it");

    static workspace_t ws;
    static flow_graph_t g;
    memset(&ws, 0, sizeof(ws));
    memset(&g, 0, sizeof(g));
    add_worker(&ws, "first", "from-first");
    add_worker(&ws, "second", "from-second");
    snprintf(g.entry, sizeof(g.entry), "first");
    snprintf(g.nodes[g.node_count++], MAX_STR, "first");
    snprintf(g.nodes[g.node_count++], MAX_STR, "second");
    add_edge(&g, "first", "second");
    add_edge(&g, "second", FLOW_END);

    put(BASE "/first/_input.txt", "left by an earlier run");
    eq_int("the graph runs", orchestrator_run(&ws, &g, "a task"), 0);

    eq_str("the entry node did not see the old message", get(BASE "/first/seen"), "");
    eq_str("the second node got the first one's answer",
           get(BASE "/second/seen"), "from-first\n");
    ok("no message is left for the first", !there(BASE "/first/_input.txt"));
    ok("no message is left for the second", !there(BASE "/second/_input.txt"));

    /* A failed run must clean up as well: it is the one that gets restarted. */
    snprintf(ws.agents[1].cfg.worker.args[1], MAX_STR, "exit 1");
    ok("a failing node fails the run", orchestrator_run(&ws, &g, "a task") != 0);
    ok("and still leaves no message", !there(BASE "/second/_input.txt"));
}

static void test_the_task_reaches_every_node(void) {
    section("every node is told the task, once");

    char buf[256];
    const char *t = orch_node_task(buf, sizeof(buf), "write about X", 1, 0, 0);
    eq_str("the entry node gets it word for word", t, "write about X");

    t = orch_node_task(buf, sizeof(buf), "write about X", 0, 0, 1);
    ok("a later node gets it too", t && strstr(t, "write about X"));
    ok("introduced as the task of the whole graph", t && strstr(t, "whole graph"));

    t = orch_node_task(buf, sizeof(buf), "write about X", 0, 1, 1);
    eq_str("a repeated visit gets only the message", t, "");

    /* No message and no task text would be an empty request, which a provider
       refuses. */
    t = orch_node_task(buf, sizeof(buf), "write about X", 0, 1, 0);
    ok("a repeated visit without a message is still told something",
       t && strstr(t, "write about X"));

    t = orch_node_task(buf, sizeof(buf), NULL, 0, 0, 1);
    eq_str("without a task, the message stands alone", t, "");
}

int main(void) {
    clean();
    if (mkdir(BASE, 0755) != 0 && errno != EEXIST) {
        ok("could not create the test directory - skipped", 1);
        return t_report("node_input");
    }
    test_messages_do_not_outlive_the_run();
    test_the_task_reaches_every_node();
    clean();
    return t_report("node_input");
}
