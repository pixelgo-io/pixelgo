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
 * A join waits for its inputs. The way back into a loop is not an input.
 *
 * Both look the same in the file: a node with two edges into it. When they were
 * treated the same, planner -> coder -> reviewer -> coder ran the planner, left
 * the coder waiting for a reviewer that could only come after it, and reported
 * success. Three of the shipped examples did that.
 *
 * The graphs run on workers, which note the order they ran in, so nothing here
 * needs a model.
 */

#define BASE "t_loop_entry_dir"

static workspace_t ws;
static flow_graph_t g;

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static const char *get(const char *path) {
    static char buf[2048];
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (f) { buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0; fclose(f); }
    return buf;
}

static void clean(void) {
    if (system("rm -rf " BASE) != 0) ok("could not clean up", 0);
}

/* What `id` answers on its first visit, and on every later one. Each visit is
   noted in `trace`, and its message in seen-1, seen-2... */
static void worker(const char *id, const char *first, const char *later) {
    agent_t *a = NULL;
    for (int i = 0; i < ws.agent_count; i++)
        if (strcmp(ws.agents[i].id, id) == 0) a = &ws.agents[i];
    if (!a) a = &ws.agents[ws.agent_count++];
    memset(a, 0, sizeof(*a));

    snprintf(a->id, sizeof(a->id), "%s", id);
    snprintf(a->dir, sizeof(a->dir), BASE "/%s", id);
    mkdir(a->dir, 0755);
    a->type = AGENT_TYPE_WORKER;
    a->limits.timeout_seconds = 10;

    char path[MAX_PATH_LEN + 16], script[1024];
    snprintf(path, sizeof(path), "%s/run.sh", a->dir);
    snprintf(script, sizeof(script),
             "echo x >> visits\n"
             "n=$(grep -c x visits)\n"
             "cat _input.txt > seen-$n 2>/dev/null\n"
             "printf '%%s ' %s >> ../trace\n"
             "if [ $n = 1 ]; then echo %s; else echo %s; fi > _output.txt\n",
             id, first, later);
    put(path, script);
    snprintf(a->cfg.worker.command, sizeof(a->cfg.worker.command), "/bin/sh");
    snprintf(a->cfg.worker.args[0], MAX_STR, "run.sh");
    a->cfg.worker.argc = 1;
}

static void start(const char *flow_text) {
    clean();
    mkdir(BASE, 0755);
    memset(&ws, 0, sizeof(ws));
    put(BASE "/t.flow", flow_text);
    ok("the graph loads", flow_load(&g, BASE "/t.flow"));
    for (int i = 0; i < g.node_count; i++) {
        char says[MAX_STR + 8];
        snprintf(says, sizeof(says), "by-%s", g.nodes[i]);
        worker(g.nodes[i], says, says);
    }
}

static void test_reach(void) {
    section("can one node lead to another without going through a third");
    start("entry a\nnode a\nnode b\nnode c\n"
          "edge a -> b\nedge b -> c\nedge c -> b when AGAIN\nedge c -> END\n");
    ok("a leads to c", flow_can_reach(&g, "a", "c", "none"));
    ok("but not around b", !flow_can_reach(&g, "a", "c", "b"));
    ok("a node leads to itself", flow_can_reach(&g, "c", "c", "b"));
    ok("c does not lead back to a", !flow_can_reach(&g, "c", "a", "none"));
}

static void test_a_loop_entered_from_outside(void) {
    section("a loop entered from outside runs");
    start("entry planner\nnode planner\nnode coder\nnode reviewer\n"
          "edge planner -> coder\nedge coder -> reviewer\n"
          "edge reviewer -> coder when NEEDS_FIX\n"
          "edge reviewer -> END when APPROVED\n");
    worker("reviewer", "NEEDS_FIX", "APPROVED");
    eq_int("the run succeeds", orchestrator_run(&ws, &g, "t"), 0);
    eq_str("in this order", get(BASE "/trace"),
           "planner coder reviewer coder reviewer ");
    eq_str("the coder first hears from the planner",
           get(BASE "/coder/seen-1"), "by-planner\n");
    eq_str("and then only from the reviewer",
           get(BASE "/coder/seen-2"), "NEEDS_FIX\n");
}

static void test_old_output_is_not_delivered(void) {
    section("an answer left by an earlier run is not delivered");
    start("entry planner\nnode planner\nnode coder\nnode reviewer\n"
          "edge planner -> coder\nedge coder -> reviewer\n"
          "edge reviewer -> coder when NEEDS_FIX\n"
          "edge reviewer -> END when APPROVED\n");
    worker("reviewer", "APPROVED", "APPROVED");
    put(BASE "/reviewer/_output.txt", "about another article");
    eq_int("the run succeeds", orchestrator_run(&ws, &g, "t"), 0);
    eq_str("the coder hears only from the planner",
           get(BASE "/coder/seen-1"), "by-planner\n");
}

static void test_a_real_join_still_waits(void) {
    section("a join still waits, also when one branch is longer");
    start("entry a\nnode a\nnode b\nnode c\nnode d\nnode e\n"
          "edge a -> b\nedge a -> c\nedge c -> d\n"
          "edge b -> e\nedge d -> e\nedge e -> END\n");
    eq_int("the run succeeds", orchestrator_run(&ws, &g, "t"), 0);
    eq_int("e ran once", (long)strlen(get(BASE "/e/visits")), 2);
    const char *seen = get(BASE "/e/seen-1");
    ok("it heard from the short branch", strstr(seen, "by-b") != NULL);
    ok("and from the long one", strstr(seen, "by-d") != NULL);
}

static void test_critics_return_together(void) {
    section("several critics return to the writer together");
    start("entry writer\nnode writer\nnode critic1\nnode critic2\nnode style\n"
          "edge writer -> critic1 when DRAFT\nedge writer -> critic2 when DRAFT\n"
          "edge writer -> style when FINAL\n"
          "edge critic1 -> writer\nedge critic2 -> writer\nedge style -> END\n");
    worker("writer", "DRAFT", "FINAL");
    eq_int("the run succeeds", orchestrator_run(&ws, &g, "t"), 0);
    eq_int("the writer ran twice", (long)strlen(get(BASE "/writer/visits")), 4);
    const char *seen = get(BASE "/writer/seen-2");
    ok("and heard from both", strstr(seen, "by-critic1") && strstr(seen, "by-critic2"));
}

static void test_a_loop_with_two_ways_in(void) {
    section("a loop with two ways in does not lock up");
    start("entry a\nnode a\nnode x\nnode y\n"
          "edge a -> x\nedge a -> y\nedge x -> y\n"
          "edge y -> x when AGAIN\nedge y -> END when DONE\n");
    worker("y", "DONE", "DONE");
    eq_int("the run succeeds", orchestrator_run(&ws, &g, "t"), 0);
    eq_str("the first in line goes first", get(BASE "/trace"), "a x y ");
}

static void test_a_missing_marker_is_a_failure(void) {
    section("stopping halfway is not reported as success");
    start("entry a\nnode a\nnode b\nedge a -> b when GO\nedge b -> END\n");
    ok("no marker: the run fails", orchestrator_run(&ws, &g, "t") != 0);

    start("entry a\nnode a\nnode b\nedge a -> b\n");
    eq_int("a last node without edges is fine", orchestrator_run(&ws, &g, "t"), 0);
}

/* Every graph we ship must get to the end: it is what people copy from. */
static void test_shipped_graphs(void) {
    section("every shipped graph reaches the end");
    static const char *files[] = {
        "demo/01-code-review.flow", "demo/02-parallel-audit.flow",
        "demo/03-build-verify.flow", "examples/01-pipeline-review.flow",
        "examples/02-fanout-workers.flow", "examples/03-multi-provider.flow",
        "examples/04-map-reduce.flow", "examples/05-read-and-filter.flow",
        "examples/06-write-and-send.flow",
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        clean();
        mkdir(BASE, 0755);
        memset(&ws, 0, sizeof(ws));
        if (!flow_load(&g, files[i])) { ok(files[i], 0); continue; }
        for (int n = 0; n < g.node_count; n++) worker(g.nodes[n], "x", "x");
        worker("reviewer", "NEEDS_FIX", "APPROVED");
        worker("validator", "RETRY", "OK");

        int rc = orchestrator_run(&ws, &g, "t");
        const char *trace = get(BASE "/trace");
        int all = 1;
        for (int n = 0; n < g.node_count; n++) {
            char want[MAX_STR + 2];
            snprintf(want, sizeof(want), "%s ", g.nodes[n]);
            if (!strstr(trace, want)) all = 0;
        }
        ok(files[i], rc == 0 && all);
    }
}

int main(void) {
    test_reach();
    test_a_loop_entered_from_outside();
    test_old_output_is_not_delivered();
    test_a_real_join_still_waits();
    test_critics_return_together();
    test_a_loop_with_two_ways_in();
    test_a_missing_marker_is_a_failure();
    test_shipped_graphs();
    clean();
    return t_report("loop_entry");
}
