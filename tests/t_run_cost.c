#include "test.h"
#include "orchestrator.h"
#include "workspace.h"
#include "events.h"
#include "usage.h"
#include "flow.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * The total of a graph run is the sum of every visit made in it.
 *
 * Usage used to be overwritten on each visit, so a loop reported its last pass
 * only; and a node the run never reached still added what it had cost in an
 * earlier run. Both made the total something other than the bill.
 */

#define BASE "t_run_cost_dir"

static void clean(void) {
    if (system("rm -rf " BASE) != 0) ok("could not clean up", 0);
}

static usage_t used(long in, long out, long cost) {
    usage_t u = {0};
    u.input_tokens = in;
    u.output_tokens = out;
    u.cost_micro_usd = cost;
    return u;
}

static void visit(const char *run, long in, long out, long cost) {
    usage_t u = used(in, out, cost);
    ok("the visit is recorded",
       usage_write_visit(BASE, "coder", run, LLM_PROVIDER_ANTHROPIC, "claude-x", &u));
}

static void expect(const char *what, long cost, int want_visits) {
    usage_t u = {0};
    int visits = 0;
    ok(what, usage_read_dir(BASE, &u, NULL, 0, NULL, &visits));
    eq_int("  the cost", u.cost_micro_usd, cost);
    eq_int("  the visits", visits, want_visits);
}

static void test_visits_add_up_within_a_run(void) {
    section("visits in the same run add up");
    visit("run-1", 100, 10, 4500);
    expect("after one visit", 4500, 1);
    visit("run-1", 50, 5, 3100);
    expect("after two visits", 7600, 2);

    usage_t u = {0};
    usage_read_dir(BASE, &u, NULL, 0, NULL, NULL);
    eq_int("the input tokens add up too", u.input_tokens, 150);
    eq_int("and the output tokens", u.output_tokens, 15);
}

static void test_another_run_starts_again(void) {
    section("another run does not add to this one");
    visit("run-2", 10, 1, 200);
    expect("the new run stands alone", 200, 1);

    /* a one-shot has no run id, and two one-shots are two separate things */
    visit("", 10, 1, 300);
    visit("", 10, 1, 400);
    expect("so does each one-shot", 400, 1);
}

static void test_display(void) {
    section("small amounts are not rounded to the cent");
    char out[24];
    usage_format_cost(12600, out, sizeof(out));
    eq_str("just over a cent", out, "$0.0126");
    usage_format_cost(1250000, out, sizeof(out));
    eq_str("a dollar and more", out, "$1.25");
    usage_format_cost(0, out, sizeof(out));
    eq_str("nothing", out, "$0.00");
}

/* --- a whole run, on workers that write usage the way an agent does ------- */

static workspace_t ws;
static flow_graph_t g;

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

/* Costs 1000 on the first visit and 3000 once the second one is added. */
static void add_worker(const char *id, const char *first, const char *later) {
    agent_t *a = &ws.agents[ws.agent_count++];
    snprintf(a->id, sizeof(a->id), "%s", id);
    snprintf(a->dir, sizeof(a->dir), BASE "/%s", id);
    mkdir(a->dir, 0755);
    a->type = AGENT_TYPE_WORKER;
    a->limits.timeout_seconds = 10;

    char path[MAX_PATH_LEN + 16], script[1024];
    snprintf(path, sizeof(path), "%s/run.sh", a->dir);
    snprintf(script, sizeof(script),
             "echo x >> visits\n"
             "if [ $(grep -c x visits) = 1 ]; then c=1000; say=%s; else c=3000; say=%s; fi\n"
             "echo $say > _output.txt\n"
             "echo \"{\\\"cost_micro_usd\\\":$c,\\\"input_tokens\\\":$c}\" > _usage.json\n",
             first, later);
    put(path, script);
    snprintf(a->cfg.worker.command, sizeof(a->cfg.worker.command), "/bin/sh");
    snprintf(a->cfg.worker.args[0], MAX_STR, "run.sh");
    a->cfg.worker.argc = 1;
}

static void test_the_live_log_adds_up(void) {
    section("the total in the live log is the sum of its lines");

    memset(&ws, 0, sizeof(ws));
    put(BASE "/t.flow",
        "entry planner\nnode planner\nnode coder\nnode reviewer\nnode rare\n"
        "edge planner -> coder\nedge coder -> reviewer\n"
        "edge reviewer -> coder when NEEDS_FIX\n"
        "edge reviewer -> rare when RARELY\nedge rare -> END\n"
        "edge reviewer -> END when APPROVED\n");
    ok("the graph loads", flow_load(&g, BASE "/t.flow"));
    add_worker("planner", "x", "x");
    add_worker("coder", "x", "x");
    add_worker("reviewer", "NEEDS_FIX", "APPROVED");
    add_worker("rare", "x", "x");
    /* what a skipped branch had cost in an earlier run */
    put(BASE "/rare/_usage.json", "{\"cost_micro_usd\":999999}");

    setenv("PIXELGO_EVENTS_FILE", BASE "/events", 1);
    events_open_from_env();
    eq_int("the run succeeds", orchestrator_run(&ws, &g, "t"), 0);
    events_close();
    unsetenv("PIXELGO_EVENTS_FILE");

    long sum = 0, total = -1;
    int lines = 0;
    char line[2048];
    FILE *f = fopen(BASE "/events", "r");
    while (f && fgets(line, sizeof(line), f)) {
        const char *c = strstr(line, "cost_micro_usd\":");
        if (!c) continue;
        long v = atol(c + strlen("cost_micro_usd\":"));
        if (strstr(line, "\"node_done\"")) { sum += v; lines++; }
        if (strstr(line, "\"graph_done\"")) total = v;
    }
    if (f) fclose(f);

    eq_int("five visits are listed", lines, 5);
    eq_int("their sum", sum, 7000);
    eq_int("is the total", total, 7000);
    ok("the skipped node reports nothing", access(BASE "/rare/_usage.json", F_OK) != 0);
}

int main(void) {
    clean();
    mkdir(BASE, 0755);
    test_visits_add_up_within_a_run();
    test_another_run_starts_again();
    test_display();
    test_the_live_log_adds_up();
    clean();
    return t_report("run_cost");
}
