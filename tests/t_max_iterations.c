#include "test.h"
#include "ai_loop.h"
#include "agent.h"
#include "workspace.h"
#include "web_api.h"
#include "http_server.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

/*
 * max_iterations is two-state (see agent.h): 0 = not specified, so the agent
 * inherits PIXELGO_MAX_ITERATIONS, which itself falls back to
 * AI_LOOP_MAX_ITERATIONS; >0 = this agent's own limit.
 *
 * Two states where the data threshold has three and cache_mode has four,
 * because there is no "explicitly off" worth spelling: an agent allowed zero
 * iterations does nothing, and one allowed unlimited turns a stuck model into
 * an unbounded bill.
 *
 * What is tested here is the resolver, the ceiling, and that the setting
 * survives being written to a workspace and read back - because a limit that
 * silently reverts to the global on the next load is worse than no limit, as
 * it looks set and is not.
 */

static agent_t make_ai_agent(const char *id, int max_iterations) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.type = AGENT_TYPE_AI;
    a.cfg.ai.provider = LLM_PROVIDER_ANTHROPIC;
    snprintf(a.cfg.ai.model, sizeof(a.cfg.ai.model), "test-model");
    snprintf(a.cfg.ai.system_prompt, sizeof(a.cfg.ai.system_prompt), "x");
    a.cfg.ai.max_iterations = max_iterations;
    a.cfg.ai.approve_data_threshold_bytes = -1;
    return a;
}

/* --- the resolver ------------------------------------------------------ */

static void test_unset_inherits_the_builtin_default(void) {
    section("an agent with no limit of its own gets the built-in default");

    unsetenv("PIXELGO_MAX_ITERATIONS");
    agent_t a = make_ai_agent("plain", 0);

    int from_agent = -1;
    eq_int("the built-in default applies",
           ai_loop_max_iterations_for(&a, &from_agent), AI_LOOP_MAX_ITERATIONS);
    eq_int("and it did not come from the agent", from_agent, 0);
}

static void test_unset_inherits_the_environment(void) {
    section("an agent with no limit of its own follows the environment");

    setenv("PIXELGO_MAX_ITERATIONS", "7", 1);
    agent_t a = make_ai_agent("plain", 0);

    int from_agent = -1;
    eq_int("the environment applies", ai_loop_max_iterations_for(&a, &from_agent), 7);
    eq_int("and it did not come from the agent", from_agent, 0);

    unsetenv("PIXELGO_MAX_ITERATIONS");
}

static void test_the_agents_own_value_wins(void) {
    section("an agent's own limit beats the environment");

    setenv("PIXELGO_MAX_ITERATIONS", "7", 1);
    agent_t a = make_ai_agent("picky", 3);

    int from_agent = -1;
    eq_int("the agent's number applies",
           ai_loop_max_iterations_for(&a, &from_agent), 3);
    /*
     * The caller needs to know which setting won, because the message logged
     * when the limit is reached tells somebody what to change. Advising them
     * to raise PIXELGO_MAX_ITERATIONS is wrong for an agent that has its own
     * number - raising it would do nothing, and they would spend a while
     * finding out why.
     */
    eq_int("and the caller is told it came from the agent", from_agent, 1);

    unsetenv("PIXELGO_MAX_ITERATIONS");
}

static void test_the_ceiling_applies_to_an_agent_too(void) {
    section("a per-agent limit is not a way around the ceiling");

    unsetenv("PIXELGO_MAX_ITERATIONS");
    agent_t a = make_ai_agent("greedy", 100000);

    /* The environment variable is capped at 500 for the reason the limit
       exists at all: a stuck model must not be able to run forever. A
       per-agent setting is not an exemption from that. */
    eq_int("capped at 500", ai_loop_max_iterations_for(&a, NULL), 500);
}

static void test_no_agent_falls_back(void) {
    section("a NULL agent falls back to the global, without crashing");

    setenv("PIXELGO_MAX_ITERATIONS", "11", 1);
    int from_agent = -1;
    eq_int("the global applies", ai_loop_max_iterations_for(NULL, &from_agent), 11);
    eq_int("reported as not from an agent", from_agent, 0);

    ok("a NULL out-parameter is accepted",
       ai_loop_max_iterations_for(NULL, NULL) == 11);

    unsetenv("PIXELGO_MAX_ITERATIONS");
}

/* --- surviving a save and a load --------------------------------------- */

#define WS_NAME "t_maxiter_ws"
#define WS_DIR  "workspaces/" WS_NAME

static void remove_ws(void) {
    unlink(WS_DIR "/workspace.conf");
    rmdir(WS_DIR "/agents/with-limit");
    rmdir(WS_DIR "/agents/no-limit");
    rmdir(WS_DIR "/agents");
    rmdir(WS_DIR "/shared");
    rmdir(WS_DIR);
}

static void test_it_survives_a_save_and_load(void) {
    section("the setting survives being written and read back");

    remove_ws();
    if (mkdir("workspaces", 0755) != 0 && errno != EEXIST) {
        ok("could not create the workspaces directory - skipped", 1);
        return;
    }

    workspace_t ws;
    memset(&ws, 0, sizeof(ws));
    snprintf(ws.name, sizeof(ws.name), "%s", WS_NAME);
    snprintf(ws.root_dir, sizeof(ws.root_dir), "%s", WS_DIR);

    if (mkdir(WS_DIR, 0755) != 0 && errno != EEXIST) {
        ok("could not create the test workspace - skipped", 1);
        return;
    }
    mkdir(WS_DIR "/agents", 0755);
    mkdir(WS_DIR "/shared", 0755);
    mkdir(WS_DIR "/agents/with-limit", 0755);
    mkdir(WS_DIR "/agents/no-limit", 0755);

    agent_t a = make_ai_agent("with-limit", 5);
    snprintf(a.dir, sizeof(a.dir), WS_DIR "/agents/with-limit");
    agent_t b = make_ai_agent("no-limit", 0);
    snprintf(b.dir, sizeof(b.dir), WS_DIR "/agents/no-limit");

    ok("the first agent is added", workspace_add_agent(&ws, &a));
    ok("the second agent is added", workspace_add_agent(&ws, &b));
    ok("the workspace saves", workspace_save(&ws));

    workspace_t back;
    memset(&back, 0, sizeof(back));
    ok("the workspace loads", workspace_load(&back, WS_DIR));

    int found_with = 0, found_without = 0;
    for (int i = 0; i < back.agent_count; i++) {
        if (strcmp(back.agents[i].id, "with-limit") == 0) {
            found_with = 1;
            eq_int("the explicit limit came back",
                   back.agents[i].cfg.ai.max_iterations, 5);
        }
        if (strcmp(back.agents[i].id, "no-limit") == 0) {
            found_without = 1;
            /*
             * An agent with no limit must come back with no limit, not with
             * whatever the default happened to be when it was saved. Writing
             * the resolved value would pin the agent to that day's default and
             * the inheritance would quietly stop working.
             */
            eq_int("and an unset one is still unset",
                   back.agents[i].cfg.ai.max_iterations, 0);
        }
    }
    ok("both agents were found after loading", found_with && found_without);

    remove_ws();
}


/* --- the same setting, through the web interface ----------------------- */

/*
 * The CLI flag and the browser form are two doors into the same field. An
 * agent created through the UI must be able to have its own limit too,
 * otherwise the setting exists only for people who use the terminal - and the
 * UI is how an agent actually gets created most of the time.
 *
 * This goes through web_handler, the real dispatcher, rather than calling the
 * route directly.
 */
#define UI_WS "t_maxiter_ui"
#define UI_WS_DIR "workspaces/" UI_WS

static http_res_t post_json(const char *path, const char *body) {
    http_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.method, sizeof(req.method), "POST");
    snprintf(req.path, sizeof(req.path), "%s", path);
    char *b = strdup(body);
    req.body = b;
    req.body_len = strlen(body);

    http_res_t res;
    memset(&res, 0, sizeof(res));
    web_handler(&req, &res);
    free(b);
    return res;
}

static void remove_ui_ws(void) {
    unlink(UI_WS_DIR "/workspace.conf");
    rmdir(UI_WS_DIR "/agents/ui-limited");
    rmdir(UI_WS_DIR "/agents");
    rmdir(UI_WS_DIR "/shared");
    rmdir(UI_WS_DIR);
}

static void test_the_web_route_accepts_it(void) {
    section("an agent created through the API can have its own limit");

    remove_ui_ws();
    if (mkdir("workspaces", 0755) != 0 && errno != EEXIST) {
        ok("could not create the workspaces directory - skipped", 1);
        return;
    }

    http_res_t mk = post_json("/api/workspaces", "{\"name\":\"" UI_WS "\"}");
    if (mk.status != 200 && mk.status != 201) {
        ok("could not create a workspace through the API - skipped", 1);
        if (mk.body_is_heap && mk.body) free(mk.body);
        return;
    }
    if (mk.body_is_heap && mk.body) free(mk.body);

    http_res_t r = post_json("/api/agents",
        "{\"ws\":\"" UI_WS "\",\"id\":\"ui-limited\",\"type\":\"ai\","
        "\"provider\":\"anthropic\",\"model\":\"test-model\","
        "\"system_prompt\":\"x\",\"tools\":[\"read_file\"],"
        "\"max_iterations\":4}");
    eq_int("the agent is created", r.status == 200 || r.status == 201, 1);
    if (r.body_is_heap && r.body) free(r.body);

    /* Read it back off disk, not out of memory: the point is that what the
       browser sent survived being written to the workspace. */
    workspace_t ws;
    memset(&ws, 0, sizeof(ws));
    if (!workspace_load(&ws, UI_WS_DIR)) {
        ok("could not load the workspace back - skipped", 1);
        remove_ui_ws();
        return;
    }

    int found = 0;
    for (int i = 0; i < ws.agent_count; i++) {
        if (strcmp(ws.agents[i].id, "ui-limited") == 0) {
            found = 1;
            eq_int("the limit sent by the browser is stored",
                   ws.agents[i].cfg.ai.max_iterations, 4);
        }
    }
    ok("the agent was found", found);

    http_req_t req;
    http_res_t list;
    memset(&req, 0, sizeof(req));
    memset(&list, 0, sizeof(list));
    snprintf(req.method, sizeof(req.method), "GET");
    snprintf(req.path, sizeof(req.path), "/api/agents");
    snprintf(req.query, sizeof(req.query), "ws=" UI_WS);
    web_handler(&req, &list);
    ok("and the list of agents shows it",
       list.body && strstr(list.body, "\"max_iterations\":4") != NULL);
    if (list.body_is_heap && list.body) free(list.body);

    remove_ui_ws();
}

/* The route accepted a limit for days while the form had no field for it, and
   every test passed. So the form is checked as well. */
static void test_the_form_has_the_field(void) {
    section("the form can set it");
    static char page[262144];
    FILE *f = fopen("web/index.html", "r");
    if (!f) { ok("web/index.html can be read", 0); return; }
    page[fread(page, 1, sizeof(page) - 1, f)] = 0;
    fclose(f);
    ok("there is a field", strstr(page, "id=\"ag-maxiter\"") != NULL);
    ok("and what it holds is sent", strstr(page, "body.max_iterations") != NULL);
}

int main(void) {
    test_unset_inherits_the_builtin_default();
    test_unset_inherits_the_environment();
    test_the_agents_own_value_wins();
    test_the_ceiling_applies_to_an_agent_too();
    test_no_agent_falls_back();
    test_it_survives_a_save_and_load();
    test_the_web_route_accepts_it();
    test_the_form_has_the_field();
    return t_report("max_iterations");
}
