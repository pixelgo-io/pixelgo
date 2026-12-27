#include "orchestrator.h"
#include "budget.h"
#include "handoff.h"
#include "tools.h"
#include "history.h"
#include "agent_run.h"
#include "shutdown.h"
#include "log.h"
#include "usage.h"
#include "provider.h"
#include "json_util.h"
#include "events.h"
#include <sys/time.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>

/*
 * Orchestrator with FAN-OUT / FAN-IN.
 *
 * Model: a "frontier" of nodes ready to run.
 *   - FAN-OUT: all nodes in the frontier run IN PARALLEL (one fork per node via
 *     agent_start), then we wait for all of them (synchronization barrier).
 *   - FAN-IN: a node with several predecessors waits for each one that can
 *     still run before it. One that can only run after it - the way back into a
 *     loop - is not waited for.
 *   - Conditional edges are evaluated on each finished node's output, so loops
 *     (reviewer -> coder when NEEDS_FIX) remain possible.
 *
 * Messages flow through files in the sandbox: each node writes _output.txt; the
 * next node receives _input.txt with the predecessors' outputs (labeled, if there
 * are several - this way a merger knows who produced what).
 */

#define MAX_FRONTIER FLOW_MAX_NODES

/* Current time in ms - so we can measure how long each node takes. */
static long long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* What the agent wrote, at most `max` bytes. Allocated; NULL if it wrote nothing. */
static char *read_agent_output(const agent_t *a, size_t max, size_t *total) {
    char path[MAX_PATH_LEN + 16];
    snprintf(path, sizeof(path), "%s/_output.txt", a->dir);
    return handoff_read(path, max, total);
}

/* Deletes the message left for this node. A message belongs to the one visit it
   was written for: left on disk, it is read again by whatever starts the agent
   next - another run of the graph, or a plain `agent run`. */
static void clear_agent_input(const agent_t *a) {
    char path[MAX_PATH_LEN + 16];
    snprintf(path, sizeof(path), "%s/_input.txt", a->dir);
    remove(path);
}

static int write_agent_input(const agent_t *a, const char *msg) {
    char path[MAX_PATH_LEN + 16];
    snprintf(path, sizeof(path), "%s/_input.txt", a->dir);
    FILE *f = fopen(path, "w");
    if (!f) { LOG_E("orch: cannot write the input for '%s'", a->id); return 0; }
    fputs(msg ? msg : "", f);
    fclose(f);
    return 1;
}

static int in_list(char list[][MAX_STR], int count, const char *id) {
    for (int i = 0; i < count; i++)
        if (strcmp(list[i], id) == 0) return 1;
    return 0;
}

static int node_index(const flow_graph_t *g, const char *id) {
    for (int i = 0; i < g->node_count; i++)
        if (strcmp(g->nodes[i], id) == 0) return i;
    return -1;
}

/* Which nodes have finished since each node last started:
   finished[n][p] = p has finished, and n has not run since. */
typedef struct {
    char finished[FLOW_MAX_NODES][FLOW_MAX_NODES];
    /* outside[n] = what n writes may repeat text from the web: it can fetch, or
       it was given something written by a node of which this is true */
    char outside[FLOW_MAX_NODES];
} arrivals_t;

static int has_arrived(const arrivals_t *arr, const flow_graph_t *g,
                       const char *node, const char *pred) {
    int n = node_index(g, node), p = node_index(g, pred);
    return n >= 0 && p >= 0 && arr->finished[n][p];
}

/* Must `node` wait? Yes if a predecessor has not finished yet and one of the
   other nodes due to run could still lead to it. */
static int must_wait(const arrivals_t *arr, const flow_graph_t *g, const char *node,
                     char due[][MAX_STR], int due_count) {
    char preds[FLOW_MAX_NODES][MAX_STR];
    int npred = flow_predecessors(g, node, preds, FLOW_MAX_NODES);

    for (int p = 0; p < npred; p++) {
        if (has_arrived(arr, g, node, preds[p])) continue;
        for (int d = 0; d < due_count; d++) {
            if (strcmp(due[d], node) == 0) continue;
            if (flow_can_reach(g, due[d], preds[p], node)) return 1;
        }
    }
    return 0;
}

/* A node's input = the outputs of the predecessors that finished since it last
   ran. The others are left out: their _output.txt is either one this node was
   already given, or left over from an earlier run of the graph. When there are
   several we label them, so the merger knows who said what.

   Each of them has HANDOFF_MAX to itself. When even that is not enough, the
   reader is told where the text stops: an agent that does not know it has half
   a text reviews the half. Returns an allocated string, or NULL if there is
   nothing to pass on. */
static char *build_input(workspace_t *ws, const flow_graph_t *g, arrivals_t *arr,
                         const char *node) {
    text_t msg = {0};

    char preds[FLOW_MAX_NODES][MAX_STR];
    int npred = 0;
    {
        char all[FLOW_MAX_NODES][MAX_STR];
        int nall = flow_predecessors(g, node, all, FLOW_MAX_NODES);
        for (int i = 0; i < nall; i++)
            if (has_arrived(arr, g, node, all[i]))
                snprintf(preds[npred++], MAX_STR, "%s", all[i]);
    }

    /*
     * Text from the web keeps its label however many nodes it goes through. A
     * summary of a hostile page is still that page's words, and a node that
     * passes it on would otherwise make it look like our own work. The label is
     * written here and not asked of the agents: an agent that was talked into
     * something would leave it out.
     */
    int outside = 0;
    for (int i = 0; i < npred; i++) {
        int p = node_index(g, preds[i]);
        if (p >= 0 && arr->outside[p]) outside = 1;
    }
    if (outside) {
        text_add(&msg, "%s\n\n", ORCH_OUTSIDE_LABEL);
        int self = node_index(g, node);
        if (self >= 0) arr->outside[self] = 1;
    }
    size_t label = msg.len;

    for (int i = 0; i < npred; i++) {
        agent_t *pa = workspace_find_agent(ws, preds[i]);
        if (!pa) continue;

        size_t total = 0;
        char *text = read_agent_output(pa, HANDOFF_MAX, &total);
        if (!text || !text[0]) { free(text); continue; }

        size_t passed = strlen(text);
        int fits = 1;
        if (npred > 1) fits = text_add(&msg, "--- Result from '%s' ---\n", preds[i]);
        fits = fits && text_add(&msg, "%s", text);
        free(text);

        if (total > passed) {
            LOG_W("orch: the output of '%s' was cut for '%s': %zu of %zu bytes passed on",
                  preds[i], node, passed, total);
            event_handoff_cut(preds[i], node, (long)passed, (long)total);
            text_add(&msg, "\n[The text of '%s' is cut here. These are the first %zu of its "
                     "%zu bytes.]", preds[i], passed, total);
        }
        if (npred > 1) text_add(&msg, "\n\n");
        if (!fits) LOG_E("orch: out of memory passing the output of '%s' to '%s'", preds[i], node);
    }
    if (msg.len == label) {   /* nobody wrote anything: no message at all */
        free(msg.data);
        return NULL;
    }
    return msg.data;
}

const char *orch_node_task(char *out, size_t out_size, const char *initial_task,
                           int is_entry_step, int visited_before, int has_input) {
    const char *task = initial_task ? initial_task : "";

    /* the start of the graph: exactly the words the person typed */
    if (is_entry_step) return initial_task;

    /* it has the task already, from its first visit, in its conversation */
    if (visited_before && has_input) return "";

    if (!task[0]) return has_input ? "" : NULL;

    snprintf(out, out_size,
             "The task the whole graph was started with (your part in it is "
             "described in your own instructions):\n%s", task);
    return out;
}

/*
 * Reads an agent's usage. The parsing lives in usage.c so the API route and
 * this report cannot disagree about what is in the file - see usage.h.
 */
static int read_agent_usage(const agent_t *a, usage_t *out, char *model, size_t model_size,
                            llm_provider_id_t *provider, int *visits) {
    return usage_read_dir(a->dir, out, model, model_size, provider, visits);
}

/*
 * The graph's cost report. This is the demonstration of the central argument:
 * it shows what it REALLY cost (mixed models) versus what it would have cost if
 * the WHOLE graph had run on the most expensive model used.
 */
static void report_costs(workspace_t *ws, const flow_graph_t *g) {
    usage_t total = {0};
    int have_any = 0;

    /* the most expensive model used in the graph - the reference for comparison */
    char most_expensive_model[MAX_STR] = "";
    llm_provider_id_t most_expensive_provider = LLM_PROVIDER_UNKNOWN;
    long highest_rate = 0;

    /* What the SAME agents, on the SAME models, would have cost with caching
       turned off entirely - i.e. every cache_write/cache_read token billed as
       a plain input token instead. Accumulated per-agent (inside the loop
       below) because the price-per-token differs by model, unlike the
       aggregate `total` which can no longer be split back out by model. */
    long total_cost_no_cache = 0;

    LOG_I("--- cost per agent ---");

    for (int i = 0; i < g->node_count; i++) {
        agent_t *a = workspace_find_agent(ws, g->nodes[i]);
        if (!a || a->type != AGENT_TYPE_AI) continue;

        usage_t u;
        char model[MAX_STR] = "";
        llm_provider_id_t prov = LLM_PROVIDER_UNKNOWN;
        int visits = 0;
        if (!read_agent_usage(a, &u, model, sizeof(model), &prov, &visits)) continue;

        have_any = 1;
        usage_add(&total, &u);

        char cost[24];
        usage_format_cost(u.cost_micro_usd, cost, sizeof(cost));
        int outcome = agent_outcome(a);
        char stopped[64] = "";
        if (run_stopped(outcome))
            snprintf(stopped, sizeof(stopped), "  STOPPED: %s", run_reason(outcome));
        if (u.cache_write_tokens || u.cache_read_tokens) {
            LOG_I("  %-16s x%-2d %-10s %-22s in=%-7ld out=%-6ld cache_w=%-6ld cache_r=%-6ld %s%s",
                  a->id, visits, provider_to_string(prov), model,
                  u.input_tokens, u.output_tokens,
                  u.cache_write_tokens, u.cache_read_tokens, cost, stopped);
        } else {
            LOG_I("  %-16s x%-2d %-10s %-22s in=%-7ld out=%-6ld %s%s",
                  a->id, visits, provider_to_string(prov), model,
                  u.input_tokens, u.output_tokens, cost, stopped);
        }

        total_cost_no_cache += usage_cost_micro(prov, model,
            u.input_tokens + u.cache_write_tokens + u.cache_read_tokens,
            u.output_tokens);

        /* we keep the model with the highest OUTPUT price (a proxy for "the expensive one") */
        long rate = usage_cost_micro(prov, model, 0, 1000000);   /* price per 1M output */
        if (rate > highest_rate) {
            highest_rate = rate;
            snprintf(most_expensive_model, sizeof(most_expensive_model), "%s", model);
            most_expensive_provider = prov;
        }
    }

    if (!have_any) return;

    char total_cost[24];
    usage_format_cost(total.cost_micro_usd, total_cost, sizeof(total_cost));

    if (total.cache_write_tokens || total.cache_read_tokens) {
        LOG_I("--- total: in=%ld out=%ld cache_write=%ld cache_read=%ld cost=%s ---",
              total.input_tokens, total.output_tokens,
              total.cache_write_tokens, total.cache_read_tokens, total_cost);
    } else {
        LOG_I("--- total: in=%ld out=%ld cost=%s ---",
              total.input_tokens, total.output_tokens, total_cost);
    }

    /* The comparison that matters for caching specifically: same agents, same
       models, cache off. Separate from the "cheap vs expensive model" savings
       below - this isolates what caching itself bought, not the model choice. */
    if (total_cost_no_cache > total.cost_micro_usd) {
        char no_cache_cost[24], cache_saved[24];
        usage_format_cost(total_cost_no_cache, no_cache_cost, sizeof(no_cache_cost));
        usage_format_cost(total_cost_no_cache - total.cost_micro_usd, cache_saved, sizeof(cache_saved));
        int cache_pct = (int)(100 - (total.cost_micro_usd * 100) / total_cost_no_cache);

        LOG_I("--- without prompt caching: %s ---", no_cache_cost);
        LOG_I("--- CACHE SAVINGS: %s (%d%%) ---", cache_saved, cache_pct);
    }

    /* The comparison that matters: what would everything have cost on the expensive model? */
    if (most_expensive_model[0] && highest_rate > 0) {
        long alt = usage_cost_if_all_on(most_expensive_provider, most_expensive_model,
                                        total.input_tokens, total.output_tokens);
        if (alt > total.cost_micro_usd) {
            char alt_cost[24], saved_cost[24];
            usage_format_cost(alt, alt_cost, sizeof(alt_cost));
            usage_format_cost(alt - total.cost_micro_usd, saved_cost, sizeof(saved_cost));
            int pct = (int)(100 - (total.cost_micro_usd * 100) / alt);

            LOG_I("--- if the whole graph had run on %s: %s ---",
                  most_expensive_model, alt_cost);
            LOG_I("--- SAVINGS: %s (%d%%) ---", saved_cost, pct);
        }
    }
}

static char g_why[600];   /* see orchestrator_why() */

const char *orchestrator_why(void) {
    return g_why;
}

/* The one way a graph ends before END: says it in the live log and remembers it.
   Returns `outcome`, so it can be returned on. */
static int graph_ends(int outcome, const char *node, const char *why) {
    snprintf(g_why, sizeof(g_why), "%.100s%s%.480s", node ? node : "", node ? ": " : "", why);
    if (run_stopped(outcome)) event_graph_stopped(g_why);
    else event_graph_failed(g_why);
    return outcome;
}

/* Why a node did not finish. An AI agent has written it down; for the rest it is
   known from how the process ended, and written down here. */
static void node_why(const agent_t *a, char *out, size_t out_size) {
    handoff_read_error(a->dir, out, out_size);
    if (out[0]) return;

    if (a->status == AGENT_TIMEOUT)
        snprintf(out, out_size, "stopped by its time limit of %ld seconds", a->limits.timeout_seconds);
    else if (shutdown_requested())
        snprintf(out, out_size, "pixelgo was stopped");
    else if (a->exit_code < 0)
        snprintf(out, out_size, "its process was killed or crashed");
    else if (a->type == AGENT_TYPE_WORKER)
        snprintf(out, out_size, "the command ended with exit code %d", a->exit_code);
    else
        snprintf(out, out_size, "the agent failed (see the log)");
    handoff_write_error(a->dir, out);
}

static int orchestrator_run_inner(workspace_t *ws, const flow_graph_t *g,
                                  const char *initial_task) {
    char frontier[MAX_FRONTIER][MAX_STR];
    int frontier_count = 0;
    char completed[MAX_FRONTIER][MAX_STR];
    int completed_count = 0;

    /* which nodes have already run, so a second visit is not told the task twice */
    char visited[FLOW_MAX_NODES][MAX_STR];
    int visited_count = 0;

    /* reached by an edge, still waiting for a predecessor; oldest first */
    char waiting[MAX_FRONTIER][MAX_STR];
    int waiting_count = 0;

    arrivals_t arr;
    memset(&arr, 0, sizeof(arr));
    for (int i = 0; i < g->node_count; i++) {
        agent_t *a = workspace_find_agent(ws, g->nodes[i]);
        arr.outside[i] = a && agent_has_tool(a, "fetch");
    }

    /* what each node had used by the end of its previous visit: the files hold
       the sum, and the event for a visit reports that visit alone */
    usage_t before[FLOW_MAX_NODES];
    memset(before, 0, sizeof(before));

    /* a node whose edges are all conditional and none matched */
    char stuck[MAX_STR] = "";

    snprintf(frontier[frontier_count++], MAX_STR, "%s", g->entry);
    LOG_I("orch: starting the graph from '%s'", g->entry);

    /* The event journal: the frontend reads it to animate the graph in real time
       (the pixels traveling along edges, the active node pulsing). */
    event_graph_start(g->entry, g->node_count);
    long long graph_start = now_ms();

    int reached_end = 0;

    /* Agents that cannot run under a budget are found before anything is paid for
       the others. */
    for (int i = 0; i < g->node_count; i++) {
        agent_t *a = workspace_find_agent(ws, g->nodes[i]);
        char why[512];
        if (!a || a->type != AGENT_TYPE_AI || budget_check(a, 0, why, sizeof(why)) >= 0) continue;
        LOG_E("orch: '%s' cannot run: %s", a->id, why);
        handoff_write_error(a->dir, why);
        event_node_failed(a->id, why);
        return graph_ends(RUN_FAILED, a->id, why);
    }

    for (int step = 0; step < ORCH_MAX_STEPS; step++) {
        /*
         * Do not open a new step into a shutdown. The agents of the step that
         * is already running are stopped by agent_wait below; starting more of
         * them here would mean forking processes for the sole purpose of
         * killing them a moment later.
         */
        if (shutdown_requested()) {
            LOG_W("orch: shutdown requested, not starting step %d", step + 1);
            return graph_ends(RUN_STOPPED_BY_SHUTDOWN, NULL, "pixelgo was stopped");
        }

        LOG_I("orch: step %d - running %d node(s) in parallel", step + 1, frontier_count);

        /* --- FAN-OUT: we start all nodes in the frontier simultaneously --- */
        agent_t *running[MAX_FRONTIER];
        int running_count = 0;

        for (int i = 0; i < frontier_count; i++) {
            agent_t *a = workspace_find_agent(ws, frontier[i]);
            if (!a) {
                LOG_E("orch: node '%s' has no corresponding agent", frontier[i]);
                for (int k = 0; k < running_count; k++) agent_stop(running[k]);
                return graph_ends(RUN_FAILED, frontier[i], "it could not be started");
            }

            int has_input = 0;
            clear_agent_input(a);
            if (step > 0) {
                char *input = build_input(ws, g, &arr, frontier[i]);
                if (input) has_input = write_agent_input(a, input);
                free(input);
            }
            handoff_clear(a->dir);

            int self = node_index(g, frontier[i]);
            if (self >= 0) memset(arr.finished[self], 0, sizeof(arr.finished[self]));

            size_t task_size = (initial_task ? strlen(initial_task) : 0) + 256;
            char *task_text = malloc(task_size);
            if (!task_text) {
                LOG_E("orch: out of memory");
                for (int k = 0; k < running_count; k++) agent_stop(running[k]);
                return graph_ends(RUN_FAILED, frontier[i], "it could not be started");
            }
            const char *base_task = orch_node_task(
                task_text, task_size, initial_task, step == 0,
                in_list(visited, visited_count, a->id), has_input);
            if (!in_list(visited, visited_count, a->id) && visited_count < FLOW_MAX_NODES)
                snprintf(visited[visited_count++], MAX_STR, "%s", a->id);
            LOG_I("orch: starting '%s'", a->id);

            event_node_start(a->id,
                a->type == AGENT_TYPE_AI ? provider_to_string(a->cfg.ai.provider) : "worker",
                a->type == AGENT_TYPE_AI ? a->cfg.ai.model : "");

            int started = agent_start(a, base_task);   /* forks: it has its own copy */
            free(task_text);
            if (started != 0) {
                LOG_E("orch: starting node '%s' failed", a->id);
                for (int k = 0; k < running_count; k++) agent_stop(running[k]);
                return graph_ends(RUN_FAILED, frontier[i], "it could not be started");
            }
            running[running_count++] = a;
        }

        /* --- BARRIER: we wait for ALL the started nodes --- */
        long long step_start = now_ms();
        /* the first node that failed, or else the first that was stopped */
        int outcome = RUN_OK;
        char ended_node[MAX_STR] = "", ended_why[512] = "";

        for (int i = 0; i < running_count; i++) {
            agent_t *a = running[i];
            if (agent_wait(a) != 0) {
                char why[512];
                node_why(a, why, sizeof(why));

                int how = shutdown_requested() ? RUN_STOPPED_BY_SHUTDOWN : agent_outcome(a);
                if (how == RUN_OK) how = RUN_FAILED;
                if (run_stopped(how)) {
                    LOG_W("orch: node '%s' was stopped: %s", a->id, why);
                    usage_t u = {0};
                    read_agent_usage(a, &u, NULL, 0, NULL, NULL);
                    int n = node_index(g, a->id);
                    event_node_stopped(a->id, why,
                                       u.cost_micro_usd - (n >= 0 ? before[n].cost_micro_usd : 0));
                } else {
                    LOG_E("orch: node '%s' failed: %s", a->id, why);
                    event_node_failed(a->id, why);
                }
                if (outcome == RUN_OK || (run_stopped(outcome) && !run_stopped(how))) {
                    outcome = how;
                    snprintf(ended_node, sizeof(ended_node), "%s", a->id);
                    snprintf(ended_why, sizeof(ended_why), "%s", why);
                }
            } else {
                /* node finished successfully: we report the cost and duration */
                usage_t sum = {0}, u;
                read_agent_usage(running[i], &sum, NULL, 0, NULL, NULL);
                u = sum;
                int n = node_index(g, running[i]->id);
                if (n >= 0) {
                    u.input_tokens   -= before[n].input_tokens;
                    u.output_tokens  -= before[n].output_tokens;
                    u.cost_micro_usd -= before[n].cost_micro_usd;
                    before[n] = sum;
                }
                event_node_done(running[i]->id, u.input_tokens, u.output_tokens,
                                u.cost_micro_usd, (long)(now_ms() - step_start));
            }
        }
        if (outcome != RUN_OK) {
            /* What it has so far is not passed on: half a review reads like a
               whole one. */
            LOG_W("orch: '%s' did not finish, the graph ends here", ended_node);
            report_costs(ws, g);
            return graph_ends(outcome, ended_node, ended_why);
        }

        completed_count = 0;
        for (int i = 0; i < frontier_count; i++)
            snprintf(completed[completed_count++], MAX_STR, "%s", frontier[i]);

        for (int i = 0; i < completed_count; i++) {
            int p = node_index(g, completed[i]);
            for (int n = 0; p >= 0 && n < g->node_count; n++) arr.finished[n][p] = 1;
        }

        /* --- compute the next candidates (fan-out + conditions). Those already
           waiting come first, so the oldest is first in line. --- */
        char candidates[MAX_FRONTIER][MAX_STR];
        int cand_count = 0;
        for (int i = 0; i < waiting_count; i++)
            snprintf(candidates[cand_count++], MAX_STR, "%s", waiting[i]);

        for (int i = 0; i < completed_count; i++) {
            agent_t *a = workspace_find_agent(ws, completed[i]);
            /* All of it: the marker is usually on the last line. */
            size_t output_total = 0;
            char *whole = read_agent_output(a, HANDOFF_SCAN_MAX, &output_total);
            const char *output = whole ? whole : "";
            if (output_total > HANDOFF_SCAN_MAX)
                LOG_W("orch: '%s' wrote %zu bytes, a marker is only looked for in the first %d",
                      completed[i], output_total, HANDOFF_SCAN_MAX);

            char targets[MAX_FRONTIER][MAX_STR];
            int nt = flow_next_all(g, completed[i], output, targets, MAX_FRONTIER);

            /*
             * Important diagnostic: if the node HAS edges, but NONE matched, it
             * means they are all conditional and the model wrote no expected
             * marker. The graph would stop SILENTLY - very hard to debug without
             * this message.
             */
            if (nt == 0) {
                int has_edges = 0, all_conditional = 1;
                char expected[256];
                expected[0] = 0;
                size_t eoff = 0;

                for (int e = 0; e < g->edge_count; e++) {
                    if (strcmp(g->edges[e].from, completed[i]) != 0) continue;
                    has_edges = 1;
                    if (!g->edges[e].condition[0]) { all_conditional = 0; continue; }

                    int n = snprintf(expected + eoff, sizeof(expected) - eoff,
                                     "%s%s", eoff ? ", " : "", g->edges[e].condition);
                    if (n > 0) eoff += (size_t)n;
                }

                if (has_edges && all_conditional) {
                    snprintf(stuck, sizeof(stuck), "%s", completed[i]);
                    LOG_W("orch: node '%s' has ONLY conditional edges (%s), but "
                          "its output contains none of the markers.",
                          completed[i], expected);
                    LOG_W("orch: the graph stops here. Either the model forgot to write "
                          "the marker, or add an unconditional edge as a fallback.");
                    LOG_W("orch: output of '%s' was: %.200s",
                          completed[i], output[0] ? output : "(empty)");
                }
            }

            for (int j = 0; j < nt; j++) {
                /* This is where the pixel travels: a message goes from completed[i] to
                   targets[j]. We also send the size (the frontend can make the pixel
                   thicker if the message is larger) and the condition that activated
                   the edge. */
                const char *cond = "";
                for (int e = 0; e < g->edge_count; e++) {
                    if (strcmp(g->edges[e].from, completed[i]) == 0 &&
                        strcmp(g->edges[e].to, targets[j]) == 0 &&
                        g->edges[e].condition[0]) {
                        cond = g->edges[e].condition;
                        break;
                    }
                }
                event_edge_flow(completed[i], targets[j], (long)output_total, cond);

                if (strcmp(targets[j], FLOW_END) == 0) {
                    LOG_I("orch: '%s' reached END", completed[i]);
                    reached_end = 1;
                    continue;
                }
                if (!in_list(candidates, cand_count, targets[j]) && cand_count < MAX_FRONTIER)
                    snprintf(candidates[cand_count++], MAX_STR, "%s", targets[j]);
            }
            free(whole);
        }

        /* --- FAN-IN: a candidate waits while something else that is due to run
           could still lead to one of its predecessors. --- */
        frontier_count = 0;
        waiting_count = 0;
        for (int i = 0; i < cand_count; i++) {
            if (must_wait(&arr, g, candidates[i], candidates, cand_count)) {
                LOG_I("orch: '%s' is waiting for another predecessor", candidates[i]);
                snprintf(waiting[waiting_count++], MAX_STR, "%s", candidates[i]);
            } else {
                snprintf(frontier[frontier_count++], MAX_STR, "%s", candidates[i]);
            }
        }

        /* Everyone is waiting for someone else, which happens when a loop has
           two ways in. Let the first in line go; the others now wait for it. */
        if (frontier_count == 0 && waiting_count > 0) {
            snprintf(frontier[frontier_count++], MAX_STR, "%s", waiting[0]);
            waiting_count--;
            memmove(waiting[0], waiting[1], (size_t)waiting_count * MAX_STR);
        }

        if (frontier_count == 0) {
            if (reached_end)
                LOG_I("orch: graph finished at END after %d steps", step + 1);
            else
                LOG_I("orch: no applicable transition, stopping (dead end)");

            /* Stopped halfway is not finished: saying OK here would report work
               that was never done. A last node with no edges at all is fine. */
            if (!reached_end && stuck[0]) {
                char why[MAX_STR + 64];
                snprintf(why, sizeof(why), "wrote none of the expected markers");
                report_costs(ws, g);
                return graph_ends(RUN_FAILED, stuck, why);
            }

            /* the cost total, for the final event */
            usage_t grand = {0};
            for (int i = 0; i < g->node_count; i++) {
                agent_t *a = workspace_find_agent(ws, g->nodes[i]);
                if (!a) continue;
                usage_t u = {0};
                if (read_agent_usage(a, &u, NULL, 0, NULL, NULL)) usage_add(&grand, &u);
            }
            event_graph_done(grand.cost_micro_usd, (long)(now_ms() - graph_start));

            report_costs(ws, g);
            return 0;
        }
    }

    LOG_E("orch: reached the limit of %d steps (possibly a loop that does not close)",
          ORCH_MAX_STEPS);
    report_costs(ws, g);
    char why[96];
    snprintf(why, sizeof(why), "stopped after %d steps, the loop does not close", ORCH_MAX_STEPS);
    return graph_ends(RUN_STOPPED_BY_STEPS, NULL, why);
}

/* A run's id: the same shape as a job id, and unique for the same reasons. */
static void generate_run_id(char out[32]) {
    static int counter = 0;
    snprintf(out, 32, "%lx%x%x",
             (unsigned long)time(NULL), (unsigned)getpid(), (unsigned)(counter++));
}

/*
 * Gives every agent in the workspace the run's id, runs the graph, and clears
 * up after it.
 *
 * Wrapped rather than done inline because orchestrator_run_inner returns from
 * six places. A setup that has to be undone at six exits is a leak waiting for
 * the seventh to be added.
 *
 * The run id is what scopes each agent's conversation to this run, so a node
 * reached a second time continues instead of starting over. See agent.h.
 *
 * WHY the histories are deleted on success and kept on failure: on success the
 * agent's answer is already in _output.txt and its cost in _usage.json, so the
 * conversation adds nothing and a hundred runs a night would leave a few
 * hundred files behind. On failure it is the only record of what the agent was
 * actually told and what it actually said, which is the one time anybody wants
 * to read it.
 */
int orchestrator_run(workspace_t *ws, const flow_graph_t *g, const char *initial_task) {
    char run_id[32];
    generate_run_id(run_id);
    g_why[0] = 0;

    for (int i = 0; i < ws->agent_count; i++)
        snprintf(ws->agents[i].run_id, sizeof(ws->agents[i].run_id), "%s", run_id);

    /* Every node of this graph starts at zero, including the ones this run will
       not reach. Agents that are not in the graph keep what they have. */
    for (int i = 0; i < g->node_count; i++) {
        agent_t *a = workspace_find_agent(ws, g->nodes[i]);
        if (!a) continue;
        usage_clear_dir(a->dir);
        a->exit_code = 0;
        a->status = AGENT_STOPPED;
        /* also of a node this run may not reach: its old answer is not a result */
        handoff_clear(a->dir);
    }

    int rc = orchestrator_run_inner(ws, g, initial_task);

    for (int i = 0; i < ws->agent_count; i++) {
        if (rc == 0) {
            history_reset(&ws->agents[i]);
        }
        /* Either way: whatever a node was told is in its conversation, and the
           file would otherwise reach the next thing that starts this agent. */
        clear_agent_input(&ws->agents[i]);
        /* Cleared either way, so nothing that runs afterwards in this process
           accidentally writes into this run's conversation. */
        ws->agents[i].run_id[0] = 0;
    }

    if (rc != 0)
        LOG_I("orch: the run's conversations were kept in the agents' "
              "directories as _history-%s.json", run_id);

    return rc;
}
