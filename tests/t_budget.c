#include "test.h"
#include "agent_run.h"
#include "budget.h"
#include "cJSON.h"
#include "flow.h"
#include "jobs.h"
#include "orchestrator.h"
#include "usage.h"
#include "workspace.h"
#include <curl/curl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * A run must not spend more than it was allowed to.
 *
 * The network is replaced: every request costs exactly one cent, and the requests
 * are counted in memory shared with the agents' processes.
 */

static int *g_requests;
static const char *g_reply;
static size_t (*g_write)(void *, size_t, size_t, void *);
static void *g_write_data;

#undef curl_easy_setopt
#undef curl_easy_getinfo
CURLcode curl_easy_setopt(CURL *c, CURLoption o, ...) {
    (void)c;
    va_list ap;
    va_start(ap, o);
    if (o == CURLOPT_WRITEFUNCTION)
        g_write = va_arg(ap, size_t (*)(void *, size_t, size_t, void *));
    else if (o == CURLOPT_WRITEDATA)
        g_write_data = va_arg(ap, void *);
    va_end(ap);
    return CURLE_OK;
}
CURLcode curl_easy_perform(CURL *c) {
    (void)c;
    char reply[4096];
    __atomic_add_fetch(g_requests, 1, __ATOMIC_SEQ_CST);
    snprintf(reply, sizeof(reply), "%s", g_reply);
    g_write(reply, 1, strlen(reply), g_write_data);
    return CURLE_OK;
}
CURLcode curl_easy_getinfo(CURL *c, CURLINFO i, ...) {
    (void)c;
    va_list ap;
    va_start(ap, i);
    if (i == CURLINFO_RESPONSE_CODE) *va_arg(ap, long *) = 200;
    va_end(ap);
    return CURLE_OK;
}

/* 20,000 output tokens at $0.50 per million: one cent. */
#define COST "\"usage\":{\"input_tokens\":0,\"output_tokens\":20000}"
#define ANSWER "{\"content\":[{\"type\":\"text\",\"text\":\"AGAIN\"}],\"stop_reason\":\"end_turn\"," COST "}"
/* never finishes: asks for a tool every time */
#define WORKING "{\"content\":[{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"list_dir\",\"input\":{\"path\":\".\"}}]," \
                "\"stop_reason\":\"tool_use\"," COST "}"

static void test_amounts(void) {
    section("amounts, as people write them");
    static const struct { const char *text; long want; } good[] = {
        { "$5", 5000000 }, { "5", 5000000 }, { "0.50", 500000 }, { "0,50", 500000 },
        { ".5", 500000 }, { "$0.05", 50000 }, { "50c", 500000 }, { "2.5c", 25000 },
        { "500000u", 500000 }, { "0.000001", 1 }, { "0", BUDGET_OFF }, { "off", BUDGET_OFF },
        { "OFF", BUDGET_OFF }, { "$0.00", BUDGET_OFF }, { " 1", 1000000 },
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        long v = -99;
        ok(good[i].text, budget_parse(good[i].text, &v) && v == good[i].want);
    }
    section("and what is not one");
    static const char *bad[] = { "", "$", "-1", "five", "5 dollars", "1,000", "1.", "1e3",
                                 "inf", "0.0000001", "0.00001c", "$5c", "1.5u", "99999999999", "5€" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        long v = -99;
        ok(bad[i][0] ? bad[i] : "(empty)", !budget_parse(bad[i], &v) && v == -99);
    }
    char s[32];
    budget_format(12345, s, sizeof(s));
    ok("shown", strcmp(s, "$0.0123") == 0);
    budget_format(12, s, sizeof(s));
    ok("a tiny one is not shown as zero", strcmp(s, "$0.000012") == 0);
}

static agent_t agent_of(const char *id, long budget) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.type = AGENT_TYPE_AI;
    a.cfg.ai.provider = LLM_PROVIDER_ANTHROPIC;
    snprintf(a.cfg.ai.model, sizeof(a.cfg.ai.model), "claude-haiku-5-5");
    snprintf(a.cfg.ai.tools[0], sizeof(a.cfg.ai.tools[0]), "list_dir");
    a.cfg.ai.tool_count = 1;
    a.cfg.ai.budget_micro_usd = budget;
    return a;
}

static void test_who_decides(void) {
    section("the agent's own budget wins over the common one");
    agent_t none = agent_of("a", BUDGET_UNSET), own = agent_of("b", 7), off = agent_of("c", BUDGET_OFF);
    unsetenv("PIXELGO_BUDGET");
    eq_int("nothing set: no limit", budget_for_agent(&none), BUDGET_OFF);
    setenv("PIXELGO_BUDGET", "0.03", 1);
    eq_int("inherited", budget_for_agent(&none), 30000);
    eq_int("its own", budget_for_agent(&own), 7);
    eq_int("explicitly none", budget_for_agent(&off), BUDGET_OFF);
    setenv("PIXELGO_BUDGET", "a lot", 1);
    char why[256] = "";
    eq_int("unreadable: refused", budget_check(&none, 0, why, sizeof(why)), -1);
    ok("  and it says so", strstr(why, "PIXELGO_BUDGET") != NULL);
    unsetenv("PIXELGO_BUDGET");

    setenv("PIXELGO_RUN_BUDGET", "0.20", 1);
    eq_int("the run inherits too", budget_for_run(BUDGET_UNSET), 200000);
    eq_int("and its own wins", budget_for_run(5), 5);
    setenv("PIXELGO_RUN_BUDGET", "x", 1);
    eq_int("unreadable: the run does not begin", budget_run_begin(budget_for_run(BUDGET_UNSET)), 0);
    unsetenv("PIXELGO_RUN_BUDGET");

    section("a model without a price");
    agent_t odd = agent_of("d", 1000);
    snprintf(odd.cfg.ai.model, sizeof(odd.cfg.ai.model), "claude-unheard-of");
    eq_int("is refused with a budget", budget_check(&odd, 0, why, sizeof(why)), -1);
    ok("  naming the model", strstr(why, "claude-unheard-of") != NULL);
    odd.cfg.ai.budget_micro_usd = BUDGET_UNSET;
    eq_int("and runs without one", budget_check(&odd, 0, why, sizeof(why)), 0);

    section("a cached read counts at its own price");
    eq_int("a tenth of the input here",
           usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-haiku-5-5", 0, 0, 0, 1000000), 10000);
}

static workspace_t ws;

static void test_it_is_saved(void) {
    section("the budget is saved and read back");
    ok("a workspace", workspace_create(&ws, "s", "workspaces"));
    agent_t a = agent_of("with", 50000), b = agent_of("without", BUDGET_UNSET), c = agent_of("off", BUDGET_OFF);
    ok("three agents", workspace_add_agent(&ws, &a) && workspace_add_agent(&ws, &b) && workspace_add_agent(&ws, &c));
    static workspace_t back;
    ok("loaded", workspace_load(&back, "workspaces/s"));
    eq_int("the amount", workspace_find_agent(&back, "with")->cfg.ai.budget_micro_usd, 50000);
    eq_int("none", workspace_find_agent(&back, "without")->cfg.ai.budget_micro_usd, BUDGET_UNSET);
    eq_int("off", workspace_find_agent(&back, "off")->cfg.ai.budget_micro_usd, BUDGET_OFF);

    ok("somebody edits it by hand", system("sed -i 's/^budget=50000u/budget=lots/' workspaces/s/workspace.conf") == 0);
    ok("loaded", workspace_load(&back, "workspaces/s"));
    eq_int("unreadable is not unlimited", workspace_find_agent(&back, "with")->cfg.ai.budget_micro_usd, BUDGET_BAD);
}

static job_t job;

/* Runs a graph as the page does. */
static void run(const char *flow, long budget, const char *reply) {
    FILE *f = fopen("t.flow", "w");
    if (f) { fputs(flow, f); fclose(f); }
    char id[JOB_ID_LEN];
    g_reply = reply;
    *g_requests = 0;
    memset(&job, 0, sizeof(job));
    if (!job_start_flow("w", "t.flow", "t", budget, id)) { ok("the job starts", 0); return; }
    for (int i = 0; i < 1500; i++) {
        if (job_get(id, &job) && job.status != JOB_RUNNING) break;
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        usleep(20 * 1000);
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "cp jobs/%s.events last.events", id);
    if (system(cmd) != 0) ok("there is a live log", 0);
}

static int logged(const char *text) {
    static char buf[262144];
    FILE *f = fopen("last.events", "r");
    if (!f) return 0;
    buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0;
    fclose(f);
    return strstr(buf, text) != NULL;
}

static cJSON *in_result(cJSON *r, const char *name) {
    return cJSON_GetObjectItemCaseSensitive(r, name);
}

#define ONE  "entry capped\nnode capped\nedge capped -> END\n"
#define LOOP "entry x\nnode x\nnode y\nedge x -> y\nedge y -> x when AGAIN\nedge y -> END when DONE\n"
#define WIDE "entry x\nnode x\nnode p\nnode q\nedge x -> p\nedge x -> q\nedge p -> END\nedge q -> END\n"

static void test_runs(void) {
    ok("a workspace", workspace_create(&ws, "w", "workspaces"));
    const char *plain[] = { "x", "y", "p", "q" };
    for (int i = 0; i < 4; i++) {
        agent_t a = agent_of(plain[i], BUDGET_UNSET);
        ok(plain[i], workspace_add_agent(&ws, &a));
    }
    agent_t capped = agent_of("capped", 25000), odd = agent_of("odd", BUDGET_UNSET);
    snprintf(odd.cfg.ai.model, sizeof(odd.cfg.ai.model), "claude-unheard-of");
    ok("one with a budget", workspace_add_agent(&ws, &capped));
    ok("one without a price", workspace_add_agent(&ws, &odd));

    section("an agent that never finishes stops at its budget");
    run(ONE, BUDGET_UNSET, WORKING);
    eq_int("2.5 cents allow three requests of one cent", *g_requests, 3);
    ok("it says whose budget, how much and what was spent",
       strstr(job.error, "capped: stopped by the budget of this agent: $0.0250, spent $0.0300") != NULL);
    ok("the live log says stopped", logged("node_stopped") && logged("graph_stopped"));
    ok("and not failed", !logged("node_failed") && !logged("graph_failed"));
    cJSON *r = cJSON_Parse(job.result);
    eq_int("so does the job", job.info.outcome, RUN_STOPPED_BY_BUDGET);
    cJSON *n = cJSON_GetArrayItem(in_result(r, "nodes"), 0);
    ok("and its entry", cJSON_IsTrue(in_result(n, "stopped")));
    ok("with what it cost", in_result(r, "total_cost_micro_usd")->valuedouble == 30000);
    cJSON_Delete(r);

    section("a loop that does not settle stops at the budget of the run");
    run(LOOP, 55000, ANSWER);
    eq_int("5.5 cents allow six", *g_requests, 6);
    ok("it says it was the run's", strstr(job.error, "stopped by the budget of the run: $0.0550, spent $0.0600") != NULL);

    section("the budget of the run also holds inside one agent");
    run(LOOP, 25000, WORKING);
    eq_int("three requests", *g_requests, 3);

    section("agents running at the same time share it");
    run(WIDE, 15000, ANSWER);
    ok("x spends one cent, then p and q one more each at most",
       job.status == JOB_DONE ? *g_requests == 3 : *g_requests == 2);

    section("within the budget nothing changes");
    run("entry p\nnode p\nnode q\nedge p -> q\nedge q -> END\n", 1000000, ANSWER);
    ok("the run is done", job.status == JOB_DONE && *g_requests == 2 && !job.error[0]);

    section("the answer that crosses the limit is kept");
    run("entry p\nnode p\nedge p -> END\n", 5000, ANSWER);
    ok("the run is done", job.status == JOB_DONE && *g_requests == 1);

    section("a price that is missing is found before anything is spent");
    run("entry x\nnode x\nnode odd\nedge x -> odd\nedge odd -> END\n", 50000, ANSWER);
    eq_int("no request was sent", *g_requests, 0);
    ok("it names the agent and the model", strstr(job.error, "odd: ") && strstr(job.error, "claude-unheard-of"));
    r = cJSON_Parse(job.result);
    ok("this one failed, it was not stopped", job.status == JOB_FAILED && job.info.outcome == RUN_FAILED);
    cJSON_Delete(r);
}

/* Really at the same time: two processes and one counter. */
static void test_the_shared_count(void) {
    section("what two processes spend is one sum");
    agent_t a = agent_of("a", BUDGET_UNSET);
    char why[256];
    ok("a run begins", budget_run_begin(200000));
    fflush(stdout);
    for (int c = 0; c < 2; c++)
        if (fork() == 0) { for (int i = 0; i < 100000; i++) budget_run_add(1); _exit(0); }
    while (wait(NULL) > 0) {}
    eq_int("both were counted", budget_check(&a, 0, why, sizeof(why)), 1);
    ok("exactly", strstr(why, "$0.2000, spent $0.2000") != NULL);
    budget_run_end();
    eq_int("the next one starts without", budget_check(&a, 0, why, sizeof(why)), 0);
}

static void test_not_started_again(void) {
    section("a single run is not started again to spend the same once more");
    static workspace_t w;
    ok("loaded", workspace_load(&w, "workspaces/w"));
    agent_t *a = workspace_find_agent(&w, "capped");
    g_reply = WORKING;
    *g_requests = 0;
    ok("it does not succeed", agent_run_supervised(a, "t", 1) != 0);
    eq_int("three requests, not six", *g_requests, 3);
    ok("it is known why", agent_outcome(a) == RUN_STOPPED_BY_BUDGET);
}

/* pricing.conf is next to the program; agents work in a directory they can
   write to, and used to look for it there. */
static void test_the_prices_are_ours(void) {
    section("the prices are ours, not the agent's");
    ok("a workspace", workspace_create(&ws, "p", "workspaces"));
    agent_t a = agent_of("capped", 25000);
    ok("an agent with a budget", workspace_add_agent(&ws, &a));
    ok("ten times the price in our file, and free in the agent's directory",
       system("echo 'anthropic claude-haiku-5-5 1 5' > pricing.conf && "
              "echo 'anthropic claude-haiku-5-5 0 0' > workspaces/p/shared/pricing.conf") == 0);
    g_reply = WORKING;
    *g_requests = 0;
    fflush(stdout);
    pid_t p = fork();   /* the prices are read once per process */
    if (p == 0) {
        agent_run_supervised(workspace_find_agent(&ws, "capped"), "t", 0);
        _exit(0);
    }
    waitpid(p, NULL, 0);
    eq_int("one request is over the budget", *g_requests, 1);
    remove("pricing.conf");
}

int main(void) {
    char dir[] = "/tmp/pixelgo_budget_XXXXXX";
    if (!mkdtemp(dir) || chdir(dir) != 0) { ok("a temporary directory", 0); return t_report("budget"); }
    g_requests = mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g_requests == MAP_FAILED) { ok("shared memory", 0); return t_report("budget"); }
    setenv("ANTHROPIC_API_KEY", "x", 1);
    unsetenv("PIXELGO_BUDGET");
    unsetenv("PIXELGO_RUN_BUDGET");
    test_the_prices_are_ours();   /* first: no price has been read yet */
    test_amounts();
    test_the_shared_count();
    test_who_decides();
    test_it_is_saved();
    test_runs();
    test_not_started_again();
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (chdir("/") != 0 || system(cmd) != 0) ok("could not clean up", 0);
    return t_report("budget");
}
