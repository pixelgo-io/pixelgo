#include "budget.h"
#include "http_server.h"
#include "web_api.h"
#include "fetch.h"
#include "send.h"
#include "metrics.h"
#include "usage.h"
#include "workspace.h"
#include "agent_run.h"
#include "ai_loop.h"
#include "history.h"
#include "provider.h"
#include "tools.h"
#include "flow.h"
#include "orchestrator.h"
#include "jobs.h"
#include "events.h"
#include "json_util.h"
#include "daemon.h"
#include "shutdown.h"
#include "version.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

/*
 * The web API. Each route calls EXACTLY the same functions as the CLI - we do
 * not duplicate logic. The web is just another "front-end" over the same core.
 *
 * The routes are listed once, in the table at the end of this file, and
 * documented in docs/API.md - the written contract. tests/t_api_contract.c
 * keeps the two in step.
 */

#define BASE_DIR "workspaces"

/* Maximum size of GET /api/jobs/{id}/data-edit-source (see that route). */
#define DATA_EDIT_SOURCE_MAX HTTP_MAX_BODY_CEILING

extern const char *WEB_INDEX_HTML;   /* in web_assets.c */

/* --- helper-e --- */

/* Gets a string field from the request's JSON body. Returns 1 on success. */
static int body_get_string(const http_req_t *req, const char *key,
                           char *out, size_t out_size) {
    out[0] = 0;
    cJSON *root = cJSON_Parse(req->body);
    if (!root) return 0;
    int ok = json_get_string(root, key, out, out_size);
    cJSON_Delete(root);
    return ok;
}

/* Loads a workspace by name. Returns 1 on success. */
static int load_ws(const char *name, workspace_t *ws) {
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s", BASE_DIR, name);
    return workspace_load(ws, path);
}

#define BUDGET_ERROR "budget must be an amount in dollars, like \"0.50\", \"50c\" or \"off\""

/* The optional "budget" of a request. Returns 0 if it is there but unreadable:
   a budget that was meant and not understood must not become no budget. */
static int read_budget(const cJSON *root, long *out) {
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(root, "budget");
    if (!b) return 1;
    return cJSON_IsString(b) && budget_parse(b->valuestring, out);
}

/* --- routes: workspaces --- */

static void route_workspaces_list(http_res_t *res) {
    cJSON *arr = cJSON_CreateArray();

    DIR *d = opendir(BASE_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;

            char conf[MAX_PATH_LEN * 2];
            snprintf(conf, sizeof(conf), "%s/%s/workspace.conf", BASE_DIR, e->d_name);
            struct stat st;
            if (stat(conf, &st) != 0) continue;

            workspace_t ws;
            if (!load_ws(e->d_name, &ws)) continue;

            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", ws.name);
            cJSON_AddNumberToObject(o, "agent_count", ws.agent_count);
            cJSON_AddItemToArray(arr, o);
        }
        closedir(d);
    }

    char out[16384];
    if (!json_serialize(arr, out, sizeof(out)))
        snprintf(out, sizeof(out), "[]");
    cJSON_Delete(arr);
    http_res_json(res, 200, out);
}

static void route_workspace_create(const http_req_t *req, http_res_t *res) {
    char name[MAX_STR];
    if (!body_get_string(req, "name", name, sizeof(name)) || name[0] == 0) {
        http_res_error(res, 400, "missing the 'name' field");
        return;
    }
    /* safe name: no '/' or '..' (would escape BASE_DIR) */
    if (strchr(name, '/') || strstr(name, "..")) {
        http_res_error(res, 400, "invalid workspace name");
        return;
    }

    workspace_t ws;
    if (!workspace_create(&ws, name, BASE_DIR)) {
        http_res_error(res, 500, "could not create the workspace");
        return;
    }
    http_res_json(res, 201, "{\"ok\":true}");
}

/* --- routes: agents --- */

static void route_agents_list(const http_req_t *req, http_res_t *res) {
    char wsname[MAX_STR];
    if (!http_query_get(req->query, "ws", wsname, sizeof(wsname))) {
        http_res_error(res, 400, "missing the 'ws' parameter");
        return;
    }

    workspace_t ws;
    if (!load_ws(wsname, &ws)) {
        http_res_error(res, 404, "no such workspace");
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < ws.agent_count; i++) {
        agent_t *a = &ws.agents[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", a->id);
        cJSON_AddStringToObject(o, "type",
            a->type == AGENT_TYPE_AI ? "ai" : "worker");

        if (a->type == AGENT_TYPE_AI) {
            cJSON_AddStringToObject(o, "provider", provider_to_string(a->cfg.ai.provider));
            cJSON_AddStringToObject(o, "model", a->cfg.ai.model);
            cJSON_AddStringToObject(o, "system_prompt", a->cfg.ai.system_prompt);

            cJSON *tools = cJSON_CreateArray();
            for (int j = 0; j < a->cfg.ai.tool_count; j++)
                cJSON_AddItemToArray(tools, cJSON_CreateString(a->cfg.ai.tools[j]));
            cJSON_AddItemToObject(o, "tools", tools);

            cJSON *allow = cJSON_CreateArray();
            for (int j = 0; j < a->cfg.ai.allowlist_count; j++)
                cJSON_AddItemToArray(allow, cJSON_CreateString(a->cfg.ai.run_command_allowlist[j]));
            cJSON_AddItemToObject(o, "allowlist", allow);

            /* Only when the agent has its own; without it the common limit
               applies, and that is not this agent's to report. */
            if (a->cfg.ai.max_iterations > 0)
                cJSON_AddNumberToObject(o, "max_iterations", a->cfg.ai.max_iterations);

            /* The same: only its own. 0 is "no limit, whatever the common one". */
            if (a->cfg.ai.budget_micro_usd > 0 || a->cfg.ai.budget_micro_usd == BUDGET_OFF)
                cJSON_AddNumberToObject(o, "budget_micro_usd",
                    a->cfg.ai.budget_micro_usd > 0 ? (double)a->cfg.ai.budget_micro_usd : 0);

            cJSON *hosts = cJSON_CreateArray();
            for (int j = 0; j < a->cfg.ai.fetch_host_count; j++)
                cJSON_AddItemToArray(hosts, cJSON_CreateString(a->cfg.ai.fetch_hosts[j]));
            cJSON_AddItemToObject(o, "fetch_hosts", hosts);

            cJSON *dest = cJSON_CreateArray();
            for (int j = 0; j < a->cfg.ai.send_host_count; j++)
                cJSON_AddItemToArray(dest, cJSON_CreateString(a->cfg.ai.send_hosts[j]));
            cJSON_AddItemToObject(o, "send_hosts", dest);

            cJSON *appr = cJSON_CreateArray();
            for (int j = 0; j < a->cfg.ai.approval_count; j++)
                cJSON_AddItemToArray(appr, cJSON_CreateString(a->cfg.ai.approval_tools[j]));
            cJSON_AddItemToObject(o, "approval", appr);
        } else {
            cJSON_AddStringToObject(o, "command", a->cfg.worker.command);
        }
        cJSON_AddItemToArray(arr, o);
    }

    char out[32768];
    if (!json_serialize(arr, out, sizeof(out)))
        snprintf(out, sizeof(out), "[]");
    cJSON_Delete(arr);
    http_res_json(res, 200, out);
}

static void route_agent_create(const http_req_t *req, http_res_t *res) {
    cJSON *root = cJSON_Parse(req->body);
    if (!root) { http_res_error(res, 400, "invalid JSON body"); return; }

    char wsname[MAX_STR], id[MAX_STR], type[16];
    if (!json_get_string(root, "ws", wsname, sizeof(wsname)) ||
        !json_get_string(root, "id", id, sizeof(id)) ||
        !json_get_string(root, "type", type, sizeof(type))) {
        cJSON_Delete(root);
        http_res_error(res, 400, "required fields: ws, id, type");
        return;
    }

    workspace_t ws;
    if (!load_ws(wsname, &ws)) {
        cJSON_Delete(root);
        http_res_error(res, 404, "no such workspace");
        return;
    }
    if (workspace_find_agent(&ws, id)) {
        cJSON_Delete(root);
        http_res_error(res, 400, "an agent with this id already exists");
        return;
    }

    agent_t agent;
    memset(&agent, 0, sizeof(agent));
    snprintf(agent.id, MAX_STR, "%s", id);

    if (strcmp(type, "ai") == 0) {
        agent.type = AGENT_TYPE_AI;

        char provider[32], model[MAX_STR];
        if (!json_get_string(root, "provider", provider, sizeof(provider)) ||
            !json_get_string(root, "model", model, sizeof(model))) {
            cJSON_Delete(root);
            http_res_error(res, 400, "an AI agent requires 'provider' and 'model'");
            return;
        }
        agent.cfg.ai.provider = provider_from_string(provider);
        if (agent.cfg.ai.provider == LLM_PROVIDER_UNKNOWN) {
            cJSON_Delete(root);
            http_res_error(res, 400, "unknown provider (anthropic|openai|gemini)");
            return;
        }
        snprintf(agent.cfg.ai.model, MAX_STR, "%s", model);
        json_get_string(root, "system_prompt", agent.cfg.ai.system_prompt,
                        sizeof(agent.cfg.ai.system_prompt));

        /* tools: array de stringuri */
        cJSON *tools = cJSON_GetObjectItemCaseSensitive(root, "tools");
        if (cJSON_IsArray(tools)) {
            cJSON *t = NULL;
            cJSON_ArrayForEach(t, tools) {
                if (!cJSON_IsString(t) || agent.cfg.ai.tool_count >= MAX_TOOLS) continue;
                snprintf(agent.cfg.ai.tools[agent.cfg.ai.tool_count], MAX_STR,
                         "%s", t->valuestring);
                agent.cfg.ai.tool_count++;
            }
        }
        /*
         * How many times this agent's loop may go round. Absent or not a
         * positive number leaves the field at 0, which means the agent
         * inherits the global - the same rule the CLI flag follows.
         */
        cJSON *mi = cJSON_GetObjectItemCaseSensitive(root, "max_iterations");
        if (cJSON_IsNumber(mi) && mi->valuedouble >= 1) {
            int v = (int)mi->valuedouble;
            agent.cfg.ai.max_iterations = v > 500 ? 500 : v;
        }

        if (!read_budget(root, &agent.cfg.ai.budget_micro_usd)) {
            cJSON_Delete(root);
            http_res_error(res, 400, BUDGET_ERROR);
            return;
        }

        /* allowlist for run_command */
        cJSON *allow = cJSON_GetObjectItemCaseSensitive(root, "allowlist");
        if (cJSON_IsArray(allow)) {
            cJSON *c = NULL;
            cJSON_ArrayForEach(c, allow) {
                if (!cJSON_IsString(c) || agent.cfg.ai.allowlist_count >= MAX_ALLOWLIST) continue;
                snprintf(agent.cfg.ai.run_command_allowlist[agent.cfg.ai.allowlist_count],
                         MAX_STR, "%s", c->valuestring);
                agent.cfg.ai.allowlist_count++;
            }
        }
        /*
         * The hosts fetch may read from. An empty list means any public host,
         * so an entry that cannot be used is an error and is not skipped:
         * dropping the only one would open what somebody meant to close.
         */
        cJSON *hosts = cJSON_GetObjectItemCaseSensitive(root, "fetch_hosts");
        if (hosts) {
            int good = cJSON_IsArray(hosts) && cJSON_GetArraySize(hosts) <= MAX_ALLOWLIST;
            cJSON *c = NULL;
            if (good) cJSON_ArrayForEach(c, hosts) {
                if (!cJSON_IsString(c) || !fetch_host_valid(c->valuestring)) { good = 0; break; }
                snprintf(agent.cfg.ai.fetch_hosts[agent.cfg.ai.fetch_host_count++],
                         MAX_STR, "%s", c->valuestring);
            }
            if (!good) {
                cJSON_Delete(root);
                http_res_error(res, 400, "fetch_hosts must be at most 16 plain host "
                               "names, like example.com");
                return;
            }
        }
        cJSON *dest = cJSON_GetObjectItemCaseSensitive(root, "send_hosts");
        if (dest) {
            int good = cJSON_IsArray(dest) && cJSON_GetArraySize(dest) <= MAX_ALLOWLIST;
            cJSON *c = NULL;
            if (good) cJSON_ArrayForEach(c, dest) {
                if (!cJSON_IsString(c) || !send_host_valid(c->valuestring)) { good = 0; break; }
                snprintf(agent.cfg.ai.send_hosts[agent.cfg.ai.send_host_count++],
                         MAX_STR, "%s", c->valuestring);
            }
            if (!good) {
                cJSON_Delete(root);
                http_res_error(res, 400, "send_hosts must be at most 16 hosts, like "
                               "example.com or example.com:8443");
                return;
            }
        }
        /* Tools the human must approve before they run. */
        cJSON *appr = cJSON_GetObjectItemCaseSensitive(root, "approval");
        if (cJSON_IsArray(appr)) {
            cJSON *c = NULL;
            cJSON_ArrayForEach(c, appr) {
                if (!cJSON_IsString(c) || agent.cfg.ai.approval_count >= MAX_TOOLS) continue;
                snprintf(agent.cfg.ai.approval_tools[agent.cfg.ai.approval_count],
                         MAX_STR, "%s", c->valuestring);
                agent.cfg.ai.approval_count++;
            }
        }
        /* Asking before each send is what happens when nothing is said. */
        if (!tool_default_approvals(&agent,
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "send_unattended")))) {
            cJSON_Delete(root);
            http_res_error(res, 400, "too many tools in 'approval'");
            return;
        }
    } else if (strcmp(type, "worker") == 0) {
        agent.type = AGENT_TYPE_WORKER;
        if (!json_get_string(root, "command", agent.cfg.worker.command,
                             sizeof(agent.cfg.worker.command))) {
            cJSON_Delete(root);
            http_res_error(res, 400, "a worker agent requires 'command'");
            return;
        }
        cJSON *args = cJSON_GetObjectItemCaseSensitive(root, "args");
        if (cJSON_IsArray(args)) {
            cJSON *a = NULL;
            cJSON_ArrayForEach(a, args) {
                if (!cJSON_IsString(a) || agent.cfg.worker.argc >= MAX_TOOLS) continue;
                snprintf(agent.cfg.worker.args[agent.cfg.worker.argc], MAX_STR,
                         "%s", a->valuestring);
                agent.cfg.worker.argc++;
            }
        }
    } else {
        cJSON_Delete(root);
        http_res_error(res, 400, "type must be 'ai' or 'worker'");
        return;
    }
    cJSON_Delete(root);

    if (!workspace_add_agent(&ws, &agent)) {
        http_res_error(res, 500, "could not add the agent");
        return;
    }
    http_res_json(res, 201, "{\"ok\":true}");
}

/* --- routes: chat --- */

/*
 * Chat: we no longer run the agent in the server process. We start a JOB (fork),
 * which runs the agent isolated, and return a job_id immediately. The client
 * polls /api/jobs/<id>.
 *
 * Why it matters:
 *   - an agent that crashes no longer takes the server with it (isolation, as in the CLI)
 *   - the HTTP request responds in milliseconds, not after the 30s the model works
 */
static void route_chat(const http_req_t *req, http_res_t *res) {
    char wsname[MAX_STR], agent_id[MAX_STR], message[8192];

    cJSON *root = cJSON_Parse(req->body);
    if (!root) { http_res_error(res, 400, "invalid JSON body"); return; }
    int ok = json_get_string(root, "ws", wsname, sizeof(wsname)) &&
             json_get_string(root, "agent", agent_id, sizeof(agent_id)) &&
             json_get_string(root, "message", message, sizeof(message));
    cJSON_Delete(root);

    if (!ok) {
        http_res_error(res, 400, "required fields: ws, agent, message");
        return;
    }

    /* We validate BEFORE the fork, so we give clear errors immediately (not via the job). */
    workspace_t ws;
    if (!load_ws(wsname, &ws)) { http_res_error(res, 404, "no such workspace"); return; }
    agent_t *agent = workspace_find_agent(&ws, agent_id);
    if (!agent) { http_res_error(res, 404, "no such agent"); return; }
    if (agent->type != AGENT_TYPE_AI) {
        http_res_error(res, 400, "chat requires an AI agent");
        return;
    }

    char job_id[JOB_ID_LEN];
    if (!job_start_chat(wsname, agent_id, message, job_id)) {
        http_res_error(res, 500, "could not start the job");
        return;
    }

    char out[256];
    snprintf(out, sizeof(out), "{\"ok\":true,\"job_id\":\"%s\"}", job_id);
    http_res_json(res, 202, out);   /* 202 Accepted: started, not finished */
}

/* "stopped" is a status here and not in /api/jobs/<id>, whose clients wait for
   "done" or "failed" and would wait for ever. */
static const char *job_status_text(const job_info_t *in) {
    return in->status == JOB_RUNNING ? "running" :
           in->status == JOB_DONE    ? "done" :
           run_stopped(in->outcome)  ? "stopped" : "failed";
}

/*
 * What ran and how it ended: GET /api/jobs
 *
 * A page of jobs, newest first, and the counts and the cost of all that match,
 * not only of the page. A page ends at `limit` jobs or when it is full, so the
 * answer keeps its maximum size however many there are.
 */
#define JOBS_LIST_MAX 131072

static void route_jobs_list(const http_req_t *req, http_res_t *res) {
    char since_s[32] = "", limit_s[16] = "", before[64] = "", kind[16] = "";
    http_query_get(req->query, "since", since_s, sizeof(since_s));
    http_query_get(req->query, "limit", limit_s, sizeof(limit_s));
    http_query_get(req->query, "before", before, sizeof(before));
    http_query_get(req->query, "kind", kind, sizeof(kind));

    char *end = NULL;
    long long since = strtoll(since_s, &end, 10);
    if (*end || since < 0) { http_res_error(res, 400, "since must be a unix time in seconds"); return; }
    long limit = limit_s[0] ? strtol(limit_s, &end, 10) : 50;
    if ((limit_s[0] && *end) || limit < 1 || limit > 100) {
        http_res_error(res, 400, "limit must be from 1 to 100");
        return;
    }
    if (kind[0] && strcmp(kind, "chat") != 0 && strcmp(kind, "flow") != 0) {
        http_res_error(res, 400, "kind must be chat or flow");
        return;
    }
    /* Where the last page ended: "<started_ms>-<id>", as given in `next`. It names
       a place in the order, so it still works if that job is gone. */
    long long before_ms = 0;
    const char *before_id = "";
    if (before[0]) {
        before_ms = strtoll(before, &end, 10);
        if (end == before || *end != '-') { http_res_error(res, 400, "invalid before"); return; }
        before_id = end + 1;
    }

    int n = 0;
    job_info_t *list = jobs_list(&n);

    cJSON *page = cJSON_CreateArray();
    char next[64] = "";
    long counts[4] = {0};   /* running, done, stopped, failed */
    double cost = 0;
    size_t size = 0;
    int full = 0;

    for (int i = 0; i < n; i++) {
        const job_info_t *j = &list[i];
        if (j->started_ms < since * 1000 || (kind[0] && strcmp(kind, j->kind) != 0)) continue;

        const char *status = job_status_text(j);
        counts[status[0] == 'r' ? 0 : status[0] == 'd' ? 1 : status[0] == 's' ? 2 : 3]++;
        cost += (double)j->cost_micro_usd;

        if (before[0] && (j->started_ms > before_ms ||
            (j->started_ms == before_ms && strcmp(j->id, before_id) >= 0))) continue;
        if (full) continue;

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", j->id);
        cJSON_AddStringToObject(o, "kind", j->kind);
        cJSON_AddStringToObject(o, "status", status);
        cJSON_AddStringToObject(o, "reason", j->status == JOB_FAILED ? run_reason(j->outcome) : "");
        cJSON_AddStringToObject(o, "error", j->error);
        cJSON_AddStringToObject(o, "ws", j->ws);
        cJSON_AddStringToObject(o, "name", j->name);
        cJSON_AddStringToObject(o, "task", j->task);
        cJSON_AddNumberToObject(o, "started_ms", (double)j->started_ms);
        cJSON_AddNumberToObject(o, "ended_ms", (double)j->ended_ms);
        cJSON_AddNumberToObject(o, "cost_micro_usd", (double)j->cost_micro_usd);

        char *text = cJSON_PrintUnformatted(o);
        size_t len = text ? strlen(text) + 1 : 0;
        free(text);
        if (cJSON_GetArraySize(page) >= limit || size + len > JOBS_LIST_MAX - 1024) {
            cJSON_Delete(o);
            full = 1;
            const cJSON *last = cJSON_GetArrayItem(page, cJSON_GetArraySize(page) - 1);
            snprintf(next, sizeof(next), "%.0f-%.31s",
                     cJSON_GetObjectItemCaseSensitive(last, "started_ms")->valuedouble,
                     cJSON_GetObjectItemCaseSensitive(last, "id")->valuestring);
            continue;
        }
        size += len;
        cJSON_AddItemToArray(page, o);
    }
    free(list);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "jobs", page);
    cJSON_AddStringToObject(o, "next", next);
    cJSON *sum = cJSON_AddObjectToObject(o, "summary");
    cJSON_AddNumberToObject(sum, "running", (double)counts[0]);
    cJSON_AddNumberToObject(sum, "done", (double)counts[1]);
    cJSON_AddNumberToObject(sum, "stopped", (double)counts[2]);
    cJSON_AddNumberToObject(sum, "failed", (double)counts[3]);
    cJSON_AddNumberToObject(sum, "total_cost_micro_usd", cost);

    char out[JOBS_LIST_MAX];
    if (!json_serialize(o, out, sizeof(out)))
        http_res_error(res, 500, "could not write the list");
    else
        http_res_json(res, 200, out);
    cJSON_Delete(o);
}

/* A job's state: /api/jobs/<id> */
static void route_job_get(const http_req_t *req, http_res_t *res) {
    /* extract the id from the path: /api/jobs/<id> */
    const char *id = req->path + strlen("/api/jobs/");
    if (!*id) { http_res_error(res, 400, "missing the job id"); return; }

    job_t job;
    if (!job_get(id, &job)) { http_res_error(res, 404, "no such job"); return; }

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", job.id);
    cJSON_AddStringToObject(o, "kind", job.kind);
    cJSON_AddStringToObject(o, "status",
        job.status == JOB_RUNNING ? "running" :
        job.status == JOB_DONE    ? "done" : "failed");

    /* A graph that failed has a result too: what its agents wrote until then, and
       what that cost. */
    int is_flow = strcmp(job.kind, "flow") == 0;
    if (job.status == JOB_DONE || (is_flow && job.status == JOB_FAILED && job.result[0])) {
        if (is_flow) {
            /* for flow, result is an object {nodes[], total_*} -> we unwrap it */
            cJSON *r = cJSON_Parse(job.result);
            if (r) {
                cJSON *nodes = cJSON_DetachItemFromObjectCaseSensitive(r, "nodes");
                cJSON_AddItemToObject(o, "outputs", nodes ? nodes : cJSON_CreateArray());

                cJSON *ti = cJSON_GetObjectItemCaseSensitive(r, "total_input_tokens");
                cJSON *to = cJSON_GetObjectItemCaseSensitive(r, "total_output_tokens");
                cJSON *tcw = cJSON_GetObjectItemCaseSensitive(r, "total_cache_write_tokens");
                cJSON *tcr = cJSON_GetObjectItemCaseSensitive(r, "total_cache_read_tokens");
                cJSON *tc = cJSON_GetObjectItemCaseSensitive(r, "total_cost_micro_usd");
                cJSON *tnc = cJSON_GetObjectItemCaseSensitive(r, "total_cost_no_cache_micro_usd");
                cJSON_AddNumberToObject(o, "total_input_tokens",  cJSON_IsNumber(ti) ? ti->valuedouble : 0);
                cJSON_AddNumberToObject(o, "total_output_tokens", cJSON_IsNumber(to) ? to->valuedouble : 0);
                cJSON_AddNumberToObject(o, "total_cache_write_tokens", cJSON_IsNumber(tcw) ? tcw->valuedouble : 0);
                cJSON_AddNumberToObject(o, "total_cache_read_tokens", cJSON_IsNumber(tcr) ? tcr->valuedouble : 0);
                cJSON_AddNumberToObject(o, "total_cost_micro_usd", cJSON_IsNumber(tc) ? tc->valuedouble : 0);
                cJSON_AddNumberToObject(o, "total_cost_no_cache_micro_usd", cJSON_IsNumber(tnc) ? tnc->valuedouble : 0);
                cJSON_Delete(r);
            } else {
                cJSON_AddItemToObject(o, "outputs", cJSON_CreateArray());
            }
        } else {
            cJSON_AddStringToObject(o, "reply", job.result);
        }
    }
    if (job.status == JOB_FAILED) {
        cJSON_AddStringToObject(o, "error", job.error);
        cJSON_AddStringToObject(o, "reason", run_reason(job.info.outcome));
        if (run_stopped(job.info.outcome)) cJSON_AddTrueToObject(o, "stopped");
    }

    char out[JOB_RESULT_MAX + 2048];
    if (!json_serialize(o, out, sizeof(out)))
        snprintf(out, sizeof(out), "{\"status\":\"failed\",\"error\":\"response too large\"}");
    cJSON_Delete(o);
    http_res_json(res, 200, out);
}

static void route_history_get(const http_req_t *req, http_res_t *res) {
    char wsname[MAX_STR], agent_id[MAX_STR];
    if (!http_query_get(req->query, "ws", wsname, sizeof(wsname)) ||
        !http_query_get(req->query, "agent", agent_id, sizeof(agent_id))) {
        http_res_error(res, 400, "missing the 'ws' and 'agent' parameters");
        return;
    }

    workspace_t ws;
    if (!load_ws(wsname, &ws)) { http_res_error(res, 404, "no such workspace"); return; }
    agent_t *agent = workspace_find_agent(&ws, agent_id);
    if (!agent) { http_res_error(res, 404, "no such agent"); return; }

    cJSON *h = history_load(agent);
    char out[131072];
    if (!json_serialize(h, out, sizeof(out)))
        snprintf(out, sizeof(out), "[]");
    cJSON_Delete(h);
    http_res_json(res, 200, out);
}

static void route_history_reset(const http_req_t *req, http_res_t *res) {
    char wsname[MAX_STR], agent_id[MAX_STR];
    cJSON *root = cJSON_Parse(req->body);
    if (!root) { http_res_error(res, 400, "invalid JSON body"); return; }
    int ok = json_get_string(root, "ws", wsname, sizeof(wsname)) &&
             json_get_string(root, "agent", agent_id, sizeof(agent_id));
    cJSON_Delete(root);
    if (!ok) { http_res_error(res, 400, "required fields: ws, agent"); return; }

    workspace_t ws;
    if (!load_ws(wsname, &ws)) { http_res_error(res, 404, "no such workspace"); return; }
    agent_t *agent = workspace_find_agent(&ws, agent_id);
    if (!agent) { http_res_error(res, 404, "no such agent"); return; }

    history_reset(agent);
    http_res_json(res, 200, "{\"ok\":true}");
}

/* --- routes: graphs --- */

/* Scans a directory for .flow files and adds them to arr. */
static void scan_flows(const char *dir, cJSON *arr) {
    DIR *d = opendir(dir);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *ext = strrchr(e->d_name, '.');
        if (!ext || strcmp(ext, ".flow") != 0) continue;

        char rel[MAX_PATH_LEN];
        snprintf(rel, sizeof(rel), "%s/%s", dir, e->d_name);
        cJSON_AddItemToArray(arr, cJSON_CreateString(rel));
    }
    closedir(d);
}

static void route_flows_list(http_res_t *res) {
    cJSON *arr = cJSON_CreateArray();

    /* demo/ first: those are the graphs that work out of the box (they have ready agents) */
    scan_flows("demo", arr);
    scan_flows("examples", arr);

    char out[8192];
    if (!json_serialize(arr, out, sizeof(out))) snprintf(out, sizeof(out), "[]");
    cJSON_Delete(arr);
    http_res_json(res, 200, out);
}

/* Checks a graph path: only from examples/, no traversal. */
/*
 * Allowed paths for graphs: only from our graph directories (examples/ and
 * demo/), no traversal. The rest is refused - an arbitrary graph from disk could
 * reference agents from other workspaces.
 */
static int flow_path_ok(const char *p) {
    if (!p || !p[0]) return 0;
    if (strstr(p, "..")) return 0;

    if (strncmp(p, "examples/", 9) == 0) return 1;
    if (strncmp(p, "demo/", 5) == 0) return 1;
    return 0;
}

/*
 * Saves a graph written in the UI: POST /api/flows  {name, content}
 *
 * The name is confined to demo/ (the same directories we list), and we validate
 * the graph BEFORE writing: a file that fails to parse would show up in the list
 * and only break when someone tries to run it.
 */
static void route_flow_save(const http_req_t *req, http_res_t *res) {
    char name[MAX_PATH_LEN];
    if (!body_get_string(req, "name", name, sizeof(name))) {
        http_res_error(res, 400, "missing the 'name' field");
        return;
    }

    cJSON *body = cJSON_Parse(req->body);
    if (!body) { http_res_error(res, 400, "invalid JSON body"); return; }
    cJSON *c = cJSON_GetObjectItemCaseSensitive(body, "content");
    if (!cJSON_IsString(c) || !c->valuestring[0]) {
        cJSON_Delete(body);
        http_res_error(res, 400, "missing the 'content' field");
        return;
    }

    /* A bare name lands in demo/; a full path must still be one of ours.
       The name is bounded well below MAX_PATH_LEN, so the prefix always fits. */
    char path[MAX_PATH_LEN + 16];
    if (strlen(name) > MAX_PATH_LEN - 16) {
        http_res_error(res, 400, "graph name too long");
        return;
    }
    if (strchr(name, '/')) {
        snprintf(path, sizeof(path), "%s", name);
    } else {
        snprintf(path, sizeof(path), "demo/%s", name);
    }
    size_t plen = strlen(path);
    if (plen < 5 || strcmp(path + plen - 5, ".flow") != 0) {
        if (plen + 6 < sizeof(path)) strcat(path, ".flow");
    }
    if (!flow_path_ok(path)) {
        cJSON_Delete(body);
        http_res_error(res, 400, "invalid graph name");
        return;
    }

    /* Validate by writing to a temporary file and parsing it, so a broken graph
       never replaces a working one. */
    char tmp[MAX_PATH_LEN + 32];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        cJSON_Delete(body);
        http_res_error(res, 500, "cannot write the graph");
        return;
    }
    fputs(c->valuestring, f);
    fclose(f);
    cJSON_Delete(body);

    flow_graph_t g;
    if (!flow_load(&g, tmp)) {
        remove(tmp);
        http_res_error(res, 400, "the graph has invalid syntax (see the log)");
        return;
    }

    if (rename(tmp, path) != 0) {
        remove(tmp);
        http_res_error(res, 500, "cannot save the graph");
        return;
    }

    LOG_I("flow: saved '%s' (%d nodes, %d edges)", path, g.node_count, g.edge_count);

    char out[MAX_PATH_LEN + 64];
    snprintf(out, sizeof(out), "{\"saved\":\"%s\"}", path);
    http_res_json(res, 200, out);
}

static void route_flow_diagram(const http_req_t *req, http_res_t *res) {
    char flow[MAX_PATH_LEN];
    if (!body_get_string(req, "flow", flow, sizeof(flow))) {
        http_res_error(res, 400, "missing the 'flow' field");
        return;
    }
    if (!flow_path_ok(flow)) {
        http_res_error(res, 400, "invalid graph path (only examples/*.flow)");
        return;
    }

    flow_graph_t g;
    if (!flow_load(&g, flow)) {
        http_res_error(res, 400, "could not load the graph");
        return;
    }

    char mermaid[8192];
    if (!flow_to_mermaid(&g, mermaid, sizeof(mermaid))) {
        http_res_error(res, 500, "the diagram does not fit");
        return;
    }

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "mermaid", mermaid);
    char out[16384];
    json_serialize(o, out, sizeof(out));
    cJSON_Delete(o);
    http_res_json(res, 200, out);
}

/* Running a graph: this becomes a job too (it can take minutes). */
static void route_flow_run(const http_req_t *req, http_res_t *res) {
    char wsname[MAX_STR], flow[MAX_PATH_LEN], task[4096];
    cJSON *root = cJSON_Parse(req->body);
    if (!root) { http_res_error(res, 400, "invalid JSON body"); return; }
    int ok = json_get_string(root, "ws", wsname, sizeof(wsname)) &&
             json_get_string(root, "flow", flow, sizeof(flow));
    task[0] = 0;
    json_get_string(root, "task", task, sizeof(task));   /* optional */
    long budget = BUDGET_UNSET;
    int budget_ok = read_budget(root, &budget);
    cJSON_Delete(root);

    if (!ok) { http_res_error(res, 400, "required fields: ws, flow"); return; }
    if (!budget_ok) { http_res_error(res, 400, BUDGET_ERROR); return; }
    if (!flow_path_ok(flow)) {
        http_res_error(res, 400, "invalid graph path (only examples/*.flow)");
        return;
    }

    /* we validate before the fork, so we give clear errors immediately */
    workspace_t ws;
    if (!load_ws(wsname, &ws)) { http_res_error(res, 404, "no such workspace"); return; }

    flow_graph_t g;
    if (!flow_load(&g, flow)) { http_res_error(res, 400, "invalid graph"); return; }

    if (!flow_validate(&g, &ws)) {
        /* A USEFUL message: we say exactly which agents are missing, not just "see the
           log". The most frequent case: you picked a graph that requires different
           agents than the ones in the selected workspace. */
        char missing[512];
        missing[0] = 0;
        size_t off = 0;

        for (int i = 0; i < g.node_count; i++) {
            if (workspace_find_agent(&ws, g.nodes[i])) continue;

            int n = snprintf(missing + off, sizeof(missing) - off,
                             "%s%s", off ? ", " : "", g.nodes[i]);
            if (n < 0) break;
            off += (size_t)n;
            if (off >= sizeof(missing) - 1) break;
        }

        char msg[1024];
        if (missing[0])
            snprintf(msg, sizeof(msg),
                     "Workspace '%s' does not have the agents required by the graph: %s. "
                     "Pick another workspace, or create the agents with these names.",
                     wsname, missing);
        else
            snprintf(msg, sizeof(msg),
                     "The graph is not valid (missing entry or an edge to a nonexistent node).");

        http_res_error(res, 400, msg);
        return;
    }

    char job_id[JOB_ID_LEN];
    if (!job_start_flow(wsname, flow, task, budget, job_id)) {
        http_res_error(res, 500, "could not start the job");
        return;
    }

    char out[256];
    snprintf(out, sizeof(out), "{\"ok\":true,\"job_id\":\"%s\"}", job_id);
    http_res_json(res, 202, out);
}

/*
 * The human's decision: POST /api/jobs/<id>/approve  {"allow": true}
 *
 * The agent is blocked in another process, polling jobs/<id>.approval. We just
 * write the verdict there; the agent picks it up and continues. Writing a file
 * is how the two processes talk - after fork they share no memory.
 */
static void route_job_approve(const http_req_t *req, http_res_t *res) {
    char id[JOB_ID_LEN];
    const char *p = req->path + strlen("/api/jobs/");
    const char *slash = strchr(p, '/');
    if (!slash) { http_res_error(res, 400, "invalid path"); return; }

    size_t len = (size_t)(slash - p);
    if (len == 0 || len >= sizeof(id)) { http_res_error(res, 400, "invalid id"); return; }
    memcpy(id, p, len);
    id[len] = 0;

    cJSON *body = cJSON_Parse(req->body);
    if (!body) { http_res_error(res, 400, "invalid JSON body"); return; }
    cJSON *allow = cJSON_GetObjectItemCaseSensitive(body, "allow");
    int allowed = cJSON_IsTrue(allow);
    cJSON_Delete(body);

    char path[1024];
    if (!jobs_approval_path(id, path, sizeof(path))) {
        http_res_error(res, 400, "invalid id"); return;
    }

    FILE *f = fopen(path, "w");
    if (!f) { http_res_error(res, 500, "cannot record the decision"); return; }
    fputs(allowed ? "allow" : "deny", f);
    fclose(f);

    LOG_I("approval: job %s -> %s", id, allowed ? "allowed" : "denied");
    http_res_json(res, 200, allowed ? "{\"allowed\":true}" : "{\"allowed\":false}");
}

/*
 * GET /api/jobs/<id>/data-edit-source
 *
 * Serves the original text a "data_edit_needed" event referred to, as plain
 * text - not wrapped in JSON, and not copied through a fixed-size buffer
 * like most routes here, because this text can be large (that is the whole
 * point of the feature). http_res_static does not copy, so we read the
 * file into a heap buffer sized to it and hand that buffer over.
 */
static void route_job_data_edit_source(const http_req_t *req, http_res_t *res) {
    char id[JOB_ID_LEN];
    const char *p = req->path + strlen("/api/jobs/");
    const char *slash = strchr(p, '/');
    if (!slash) { http_res_error(res, 400, "invalid path"); return; }

    size_t len = (size_t)(slash - p);
    if (len == 0 || len >= sizeof(id)) { http_res_error(res, 400, "invalid id"); return; }
    memcpy(id, p, len);
    id[len] = 0;

    char path[1024];
    if (!jobs_data_edit_source_path(id, path, sizeof(path))) {
        http_res_error(res, 400, "invalid id"); return;
    }

    FILE *f = fopen(path, "rb");
    if (!f) { http_res_error(res, 404, "no pending data-edit request"); return; }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) { fclose(f); http_res_error(res, 500, "cannot read the source file"); return; }

    /*
     * The contract gives every route a maximum, and this one used to have
     * none: a client (the UI now, pixelgo-ops later) would receive whatever
     * size the file had. The cap is HTTP_MAX_BODY_CEILING, the largest body
     * the server accepts back - an edited text bigger than that could not be
     * returned through POST .../data-edit anyway, so showing it would be
     * pointless. Checked before allocating, so an oversized file costs
     * nothing.
     */
    if ((unsigned long)size > DATA_EDIT_SOURCE_MAX) {
        fclose(f);
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "the request is too large to display (%ld bytes, maximum %d)",
                 size, DATA_EDIT_SOURCE_MAX);
        http_res_error(res, 500, msg);
        return;
    }

    char *buf = malloc((size_t)size + 1);
    if (!buf) { fclose(f); http_res_error(res, 500, "out of memory"); return; }

    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[got] = 0;

    http_res_static(res, 200, "text/plain; charset=utf-8", buf, got);
    /* http_res_static does not copy and marks the body as static, which is
       right for WEB_INDEX_HTML but not for this heap buffer: without the flag
       below it was never freed. Marking it heap hands ownership to the
       response layer, which frees it after sending. */
    res->body_is_heap = 1;
}

/*
 * POST /api/jobs/<id>/data-edit
 *   {"allow": true, "text": "..."}   -> approve with edited/resent text
 *   {"allow": true}                  -> approve UNCHANGED (no "text" key)
 *   {"allow": false}                 -> deny
 *
 * The human's decision for an editable-approval request: same "write a
 * verdict file, the agent polls it" pattern as route_job_approve, except
 * the file also carries the (possibly edited) text when allowed. The
 * request body itself is capped by http_max_body() (see http_server.h) -
 * 64KB by default, raisable via PIXELGO_HTTP_MAX_BODY up to a 4MB ceiling -
 * the same limit every other POST route here is already subject to, not a
 * new restriction introduced for this route.
 *
 * The "unchanged" case (omitting "text" entirely) exists because the
 * SOURCE text served by the sibling GET route has no such cap - a human can
 * review a block larger than even the configured ceiling in the browser but
 * cannot always re-upload it whole through this same capped body. Omitting
 * "text" tells the agent to keep using what it already had, without the
 * browser ever sending it back.
 */
static void route_job_data_edit_decision(const http_req_t *req, http_res_t *res) {
    char id[JOB_ID_LEN];
    const char *p = req->path + strlen("/api/jobs/");
    const char *slash = strchr(p, '/');
    if (!slash) { http_res_error(res, 400, "invalid path"); return; }

    size_t len = (size_t)(slash - p);
    if (len == 0 || len >= sizeof(id)) { http_res_error(res, 400, "invalid id"); return; }
    memcpy(id, p, len);
    id[len] = 0;

    cJSON *body = cJSON_Parse(req->body);
    if (!body) { http_res_error(res, 400, "invalid JSON body"); return; }
    cJSON *allow = cJSON_GetObjectItemCaseSensitive(body, "allow");
    int allowed = cJSON_IsTrue(allow);

    /*
     * Presence of "text" (not just truthiness) is what means "edited": the
     * browser either omits it entirely for "approve unchanged" (used when
     * the source is too large to round-trip through this same 64KB-capped
     * body), or always includes it - even as an empty string - when the
     * human genuinely means "replace with nothing". Checking for the key
     * itself, not just a non-empty value, is what keeps those two apart.
     */
    int has_text = cJSON_HasObjectItem(body, "text");
    cJSON *text = has_text ? cJSON_GetObjectItemCaseSensitive(body, "text") : NULL;
    if (allowed && has_text && !cJSON_IsString(text)) {
        cJSON_Delete(body);
        http_res_error(res, 400, "'text' must be a string when present"); return;
    }
    const char *text_str = (allowed && has_text) ? text->valuestring : NULL;

    char path[1024];
    if (!jobs_data_edit_path(id, path, sizeof(path))) {
        cJSON_Delete(body);
        http_res_error(res, 400, "invalid id"); return;
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        cJSON_Delete(body);
        http_res_error(res, 500, "cannot record the decision"); return;
    }
    if (allowed) {
        fputs("allow", f);
        if (text_str) {
            fputs("E", f);
            fputs(text_str, f);
        } else {
            fputs("U", f);   /* approved unchanged: no text follows */
        }
    } else {
        fputs("deny", f);
    }
    fclose(f);
    cJSON_Delete(body);

    LOG_I("data_edit: job %s -> %s", id, allowed ? "allowed" : "denied");
    http_res_json(res, 200, allowed ? "{\"allowed\":true}" : "{\"allowed\":false}");
}

/*
 * A job's events: /api/jobs/<id>/events?from=N
 * The frontend polls and receives only the NEW events (from index N), so it does
 * not retransmit the whole journal on each request.
 * Response: {"events":[...], "next":N}
 *
 * Events are returned in BOUNDED batches. This matters more than it looks: the
 * response is serialized into a fixed buffer, and json_serialize refuses to
 * truncate (truncated JSON is invalid JSON), so an oversized batch used to fall
 * through to an empty response with `next` unchanged. The client then asked for
 * the same range again, got empty again, and the UI silently stopped updating -
 * including the approval dialog, leaving the agent waiting for a decision the
 * human was never shown.
 *
 * A single `docker compose build` streams enough output to blow past any
 * reasonable buffer, so this is the normal case, not an edge case. Capping the
 * batch keeps every response well inside the buffer; the client simply comes
 * back for the rest, which it already does on every poll.
 */
#define EVENTS_MAX_BATCH      400      /* events per response  */
#define EVENTS_MAX_BODY     98304      /* 96 KB, well under the 128 KB buffer */

static void route_job_events(const http_req_t *req, http_res_t *res) {
    /* extract the id: /api/jobs/<id>/events */
    char id[JOB_ID_LEN];
    const char *p = req->path + strlen("/api/jobs/");
    const char *slash = strchr(p, '/');
    if (!slash) { http_res_error(res, 400, "invalid path"); return; }

    size_t len = (size_t)(slash - p);
    if (len == 0 || len >= sizeof(id)) { http_res_error(res, 400, "invalid id"); return; }
    memcpy(id, p, len);
    id[len] = 0;

    char from_s[16];
    int from = 0;
    if (http_query_get(req->query, "from", from_s, sizeof(from_s)))
        from = atoi(from_s);
    if (from < 0) from = 0;

    char path[1024];
    if (!jobs_events_path(id, path, sizeof(path))) {
        http_res_error(res, 400, "invalid id");
        return;
    }

    FILE *f = fopen(path, "r");
    if (!f) {
        /* the journal does not exist yet (the job just started) - not an error */
        http_res_json(res, 200, "{\"events\":[],\"next\":0}");
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    char line[2048];
    int index = 0;
    int sent = 0;
    size_t bytes = 0;

    while (fgets(line, sizeof(line), f)) {
        if (index < from) { index++; continue; }   /* already delivered */

        /* Stop at either cap. `index` is not advanced for what we do not send,
           so `next` points exactly at the first event the client still needs. */
        if (sent >= EVENTS_MAX_BATCH || bytes >= EVENTS_MAX_BODY) break;

        line[strcspn(line, "\n")] = 0;
        if (!line[0]) { index++; continue; }

        cJSON *ev = cJSON_Parse(line);
        if (ev) {
            cJSON_AddItemToArray(arr, ev);
            bytes += strlen(line) + 2;   /* the comma and quoting overhead */
            sent++;
        }
        index++;
    }
    fclose(f);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "events", arr);
    cJSON_AddNumberToObject(o, "next", index);

    char out[131072];
    if (!json_serialize(o, out, sizeof(out))) {
        /*
         * Should be unreachable now that batches are capped, but if it ever
         * happens we must not hand back `next` unchanged - that is the silent
         * stall this whole function is written to avoid. Advancing past one
         * event loses that event and keeps the stream moving, which is the
         * lesser harm, and the log says so plainly.
         */
        LOG_W("events: job %s batch did not fit at index %d, skipping one event",
              id, from);
        snprintf(out, sizeof(out), "{\"events\":[],\"next\":%d}", from + 1);
    }
    cJSON_Delete(o);
    http_res_json(res, 200, out);
}

/*
 * A graph's structure: /api/flow/graph  {flow}
 * The frontend needs nodes + edges in order to DRAW the graph (SVG) before the
 * run starts. Until now we sent only Mermaid (text), which cannot be animated.
 */
static void route_flow_graph(const http_req_t *req, http_res_t *res) {
    char flow[MAX_PATH_LEN];
    if (!body_get_string(req, "flow", flow, sizeof(flow))) {
        http_res_error(res, 400, "missing the 'flow' field");
        return;
    }
    if (!flow_path_ok(flow)) {
        http_res_error(res, 400, "invalid graph path (only examples/*.flow)");
        return;
    }

    flow_graph_t g;
    if (!flow_load(&g, flow)) {
        http_res_error(res, 400, "could not load the graph");
        return;
    }

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "entry", g.entry);

    cJSON *nodes = cJSON_CreateArray();
    for (int i = 0; i < g.node_count; i++)
        cJSON_AddItemToArray(nodes, cJSON_CreateString(g.nodes[i]));
    cJSON_AddItemToObject(o, "nodes", nodes);

    cJSON *edges = cJSON_CreateArray();
    for (int i = 0; i < g.edge_count; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "from", g.edges[i].from);
        cJSON_AddStringToObject(e, "to", g.edges[i].to);
        cJSON_AddStringToObject(e, "condition", g.edges[i].condition);
        cJSON_AddItemToArray(edges, e);
    }
    cJSON_AddItemToObject(o, "edges", edges);

    char out[32768];
    if (!json_serialize(o, out, sizeof(out)))
        snprintf(out, sizeof(out), "{}");
    cJSON_Delete(o);
    http_res_json(res, 200, out);
}

/* --- dispatcher --- */

/*
 * GET /api/limits
 *
 * Exposes runtime-configured server limits the frontend needs to reason
 * about locally, instead of hard-coding values that could drift from
 * reality (e.g. PIXELGO_HTTP_MAX_BODY can raise the request body cap - the
 * data-edit dialog's byte counter needs the REAL number, not the original
 * 64KB default, or it would disable "Send trimmed" too early).
 */
static void route_limits(http_res_t *res) {
    char json[128];
    snprintf(json, sizeof(json), "{\"http_max_body\":%zu}", http_max_body());
    http_res_json(res, 200, json);
}

/* --- routes: logs --- */

#define LOGS_LINES_DEFAULT 200
#define LOGS_LINES_MAX     1000

/*
 * The byte budget for the lines we return.
 *
 * The route's contract cap is 131072, and the cap is enforced in one place for
 * every route: a body over it is replaced with a 500. So a tail that happens to
 * be large would not come back truncated, it would come back as an error - the
 * failure /api/history has today, where a history at its own token budget is
 * several times larger than the route that serves it.
 *
 * No line count prevents it, because a single logged tool result can be larger
 * than any sensible number of ordinary lines. The budget has to be in bytes,
 * and it has to be enforced here rather than discovered there. Well under the
 * cap, since the JSON escaping of control characters can expand a line.
 */
#define LOGS_BYTE_BUDGET   (96 * 1024)

/* How far back we are willing to read to find the requested lines. The log is
   append-only and unbounded; this is the only thing that stops a request from
   reading a gigabyte to answer a question about the last 200 lines. */
#define LOGS_SCAN_LIMIT    (4 * 1024 * 1024)

/*
 * GET /api/logs - the end of pixelgo.log, for `pixelgo-ops logs`.
 *
 * Reads backwards from the end rather than forwards from the start: the log
 * grows without bound and the interesting part is always the last page of it.
 *
 * Two things about this route are worth knowing before changing it.
 *
 * It makes log content remotely readable, which promotes "never log a secret"
 * from hygiene to a security boundary. The provider key already must never
 * reach a log line; after this route, that rule is load-bearing.
 *
 * And the content is attacker-influenced: an agent's output, a tool's output, a
 * hostname from a page it fetched. It is escaped as JSON by cJSON, which makes
 * it safe to parse - not safe to print. A line can carry terminal escape
 * sequences, and docs/API.md puts the duty of stripping them on the client,
 * because the server's copy of the record should be the record.
 */
static void route_logs(const http_req_t *req, http_res_t *res) {
    char lines_s[32];
    long want = LOGS_LINES_DEFAULT;

    if (http_query_get(req->query, "lines", lines_s, sizeof(lines_s))) {
        char *end = NULL;
        long v = strtol(lines_s, &end, 10);
        /* A value we cannot read is a mistake worth naming, not one to paper
           over with the default: a client asking for "last" or "1O0" wants
           something specific and should be told it did not arrive. */
        if (end == lines_s || v <= 0) {
            http_res_error(res, 400, "lines must be a positive integer");
            return;
        }
        want = v > LOGS_LINES_MAX ? LOGS_LINES_MAX : v;
    }

    FILE *f = fopen(DAEMON_LOG_FILE, "rb");
    if (!f) {
        /* A server started without --daemon writes no log file at all: its
           output went to the terminal. An empty answer is the truthful one -
           there is no log here - and it is not an error. */
        http_res_json(res, 200, "{\"lines\":[],\"truncated\":false}");
        return;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        http_res_error(res, 500, "cannot read the log");
        return;
    }
    long size = ftell(f);
    if (size < 0) { fclose(f); http_res_error(res, 500, "cannot read the log"); return; }

    long scan = size > LOGS_SCAN_LIMIT ? LOGS_SCAN_LIMIT : size;
    char *buf = malloc((size_t)scan + 1);
    if (!buf) { fclose(f); http_res_error(res, 500, "out of memory"); return; }

    if (fseek(f, size - scan, SEEK_SET) != 0 ||
        fread(buf, 1, (size_t)scan, f) != (size_t)scan) {
        free(buf);
        fclose(f);
        http_res_error(res, 500, "cannot read the log");
        return;
    }
    fclose(f);
    buf[scan] = 0;

    /*
     * Walk backwards collecting line starts, stopping at the line count, at the
     * byte budget, or at the top of what we read - whichever comes first.
     *
     * A trailing newline is skipped so that a log ending in "\n" does not
     * report a final empty line.
     */
    long end_pos = scan;
    if (end_pos > 0 && buf[end_pos - 1] == '\n') end_pos--;

    /* An empty log has no lines. Without this, the walk below finds the one
       zero-length stretch between the start and the end and reports a single
       empty line, which is a different claim from "nothing has been logged". */
    if (end_pos == 0) {
        free(buf);
        http_res_json(res, 200, "{\"lines\":[],\"truncated\":false}");
        return;
    }

    long *starts = malloc(sizeof(long) * (size_t)want);
    if (!starts) { free(buf); http_res_error(res, 500, "out of memory"); return; }

    int count = 0;
    long bytes = 0;
    long cut = end_pos;          /* one past the end of the oldest line kept */
    int truncated = 0;

    for (long i = end_pos - 1; i >= -1 && count < (int)want; i--) {
        if (i >= 0 && buf[i] != '\n') continue;

        long line_start = i + 1;
        long line_len = cut - line_start;

        if (bytes + line_len > LOGS_BYTE_BUDGET) { truncated = 1; break; }

        starts[count++] = line_start;
        bytes += line_len;
        cut = i;                 /* the newline itself is not part of a line */
        if (i < 0) break;
    }

    /* We read a window, not the file: if the window did not reach the start of
       the file and we stopped for want of lines, there is more above. */
    if (!truncated && count >= (int)want && (scan < size || cut > 0)) truncated = 1;
    if (scan < size && count < (int)want) truncated = 1;

    /*
     * One line can be larger than the whole budget - a logged tool result, a
     * dumped response body. The loop above then fits nothing and we would
     * answer with an empty array and a flag: "there are logs, you may not have
     * any of them". That is the one case where the enormous line is usually the
     * thing being looked for, so return its beginning instead.
     *
     * Its beginning, not its end: the informative part of a log line is the
     * timestamp, the level and the start of the message, and the payload that
     * made it huge comes after.
     */
    long forced_len = 0;
    if (count == 0) {
        long last_nl = -1;
        for (long i = end_pos - 1; i >= 0; i--) {
            if (buf[i] == '\n') { last_nl = i; break; }
        }
        long line_start = last_nl + 1;
        forced_len = LOGS_BYTE_BUDGET;
        if (line_start + forced_len > end_pos) forced_len = end_pos - line_start;

        /*
         * Do not cut in the middle of a UTF-8 sequence: the bytes would still
         * be valid JSON after escaping, but the string would not be valid
         * UTF-8, and a strict parser on the client is entitled to reject the
         * whole response over it.
         */
        while (forced_len > 0 &&
               (unsigned char)buf[line_start + forced_len - 1] >= 0x80 &&
               (unsigned char)buf[line_start + forced_len - 1] <= 0xBF) {
            forced_len--;   /* a continuation byte */
        }
        if (forced_len > 0 && (unsigned char)buf[line_start + forced_len - 1] >= 0xC0)
            forced_len--;   /* a lead byte whose sequence we just removed */

        starts[0] = line_start;
        count = 1;
        truncated = 1;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr) {
        if (root) cJSON_Delete(root);
        if (arr) cJSON_Delete(arr);
        free(starts); free(buf);
        http_res_error(res, 500, "out of memory");
        return;
    }

    /* Oldest first, as the contract says, so the array is built in reverse of
       the order the lines were found. */
    for (int i = count - 1; i >= 0; i--) {
        long start = starts[i];
        long next = (i == 0) ? end_pos : starts[i - 1] - 1;
        long len = next - start;
        if (len < 0) len = 0;
        if (forced_len > 0) len = forced_len;   /* the one over-size line */

        char *line = malloc((size_t)len + 1);
        if (!line) break;
        memcpy(line, buf + start, (size_t)len);
        line[len] = 0;
        cJSON_AddItemToArray(arr, cJSON_CreateString(line));
        free(line);
    }

    cJSON_AddItemToObject(root, "lines", arr);
    cJSON_AddBoolToObject(root, "truncated", truncated ? 1 : 0);

    free(starts);
    free(buf);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) { http_res_error(res, 500, "out of memory"); return; }

    /* http_res_static does not copy, which is right for a literal and wrong for
       this buffer; the flag hands ownership to the response layer, which frees
       it after sending. Same pattern as the UI route above. */
    http_res_static(res, 200, "application/json; charset=utf-8", out, strlen(out));
    res->body_is_heap = 1;
}

/*
 * GET /api/metrics - the counters, as numbers.
 *
 * WHY numbers and not prose: this route exists for a watcher that runs when
 * nobody is looking. One that had to grep log lines would break the first time
 * somebody reworded a message, and the counters it reads are already in the
 * log as sentences - a sandbox refusal is a LOG_W and nothing else.
 *
 * WHY a snapshot and not a history: monotonic counters since the server
 * started. Two reads and a subtraction give a rate, which is what a rate is.
 * Storing a series here would be pixelgo growing a database it has no use for.
 *
 * `enabled` is the field to read first. False means every number below it is a
 * zero that was never counted, which a reader has to be able to tell from a
 * zero that was - and that happens when the shared mapping could not be made,
 * or when something other than `serve` is answering.
 *
 * The response cannot grow with how much work has happened, and the cap is
 * arithmetic rather than hope:
 *
 *   counters: METRICS_MAX_AGENTS (32) x (METRICS_ID_MAX id + four numbers
 *             + keys) ~ 32 x 200 =  6.4 KB
 *   usage:    MAX_AGENTS (32) x (MAX_STR id + MAX_STR model + provider
 *             + five numbers + keys) ~ 32 x 800 = 25.6 KB
 *   tools:    METRICS_MAX_TOOLS (24) x (name + three numbers
 *             + keys) ~ 24 x 120                        =  2.9 KB
 *   envelope, totals, workspace name                    ~  1 KB
 *                                                         -------
 *                                                          36 KB
 *
 * The declared maximum is 65536, which leaves room for a field being added
 * later without the route starting to answer 500. `agents_dropped` says how
 * many agents asked for a counter slot and did not get one, so a breakdown
 * that does not add up to the totals explains itself instead of looking like a
 * counting bug. That is the /api/history collision not repeated - see #44.
 */
static void route_metrics(const http_req_t *req, http_res_t *res) {
    metrics_snapshot_t m;
    metrics_read(&m);

    cJSON *root = cJSON_CreateObject();
    if (!root) { http_res_error(res, 500, "out of memory"); return; }

    cJSON_AddBoolToObject(root, "enabled", m.enabled ? 1 : 0);
    cJSON_AddNumberToObject(root, "started_unix", (double)m.started_unix);
    cJSON_AddNumberToObject(root, "uptime_seconds", (double)m.uptime_seconds);

    cJSON *tot = cJSON_CreateObject();
    cJSON_AddNumberToObject(tot, "tool_calls", (double)m.tool_calls);
    cJSON_AddNumberToObject(tot, "tool_errors", (double)m.tool_errors);
    cJSON_AddNumberToObject(tot, "sandbox_refusals", (double)m.sandbox_refusals);
    cJSON_AddNumberToObject(tot, "repeated_calls", (double)m.repeated_calls);
    cJSON_AddNumberToObject(tot, "tool_ms", (double)m.tool_ms);
    cJSON_AddNumberToObject(tot, "approval_waits", (double)m.approval_waits);
    cJSON_AddNumberToObject(tot, "approvals_denied", (double)m.approvals_denied);
    cJSON_AddNumberToObject(tot, "approval_wait_ms", (double)m.approval_wait_ms);
    cJSON_AddItemToObject(root, "totals", tot);

    cJSON_AddNumberToObject(root, "agents_dropped", (double)m.agents_dropped);
    cJSON_AddNumberToObject(root, "agent_slots", (double)METRICS_MAX_AGENTS);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < m.agent_count; i++) {
        cJSON *a = cJSON_CreateObject();
        /* Through cJSON rather than snprintf: an agent id is whatever somebody
           typed, and a quote in it would otherwise end the string early and
           produce JSON that is not JSON. */
        cJSON_AddStringToObject(a, "id", m.agents[i].id);
        cJSON_AddNumberToObject(a, "tool_calls", (double)m.agents[i].tool_calls);
        cJSON_AddNumberToObject(a, "tool_errors", (double)m.agents[i].tool_errors);
        cJSON_AddNumberToObject(a, "sandbox_refusals",
                                (double)m.agents[i].sandbox_refusals);
        cJSON_AddNumberToObject(a, "repeated_calls",
                                (double)m.agents[i].repeated_calls);
        cJSON_AddNumberToObject(a, "tool_ms", (double)m.agents[i].tool_ms);
        cJSON_AddNumberToObject(a, "approval_waits",
                                (double)m.agents[i].approval_waits);
        cJSON_AddNumberToObject(a, "approvals_denied",
                                (double)m.agents[i].approvals_denied);
        cJSON_AddNumberToObject(a, "approval_wait_ms",
                                (double)m.agents[i].approval_wait_ms);
        cJSON_AddItemToArray(arr, a);
    }
    cJSON_AddItemToObject(root, "agents", arr);

    /*
     * The same calls, broken down by tool instead of by agent.
     *
     * Two views of one set of calls, because they answer different questions.
     * Per agent says which part of a graph is in trouble. Per tool says what
     * kind: twenty run_command errors is a build that will not build, twenty
     * read_file errors is an agent hunting for something that is not there,
     * and the per-agent number cannot tell those apart.
     */
    cJSON_AddNumberToObject(root, "tools_dropped", (double)m.tools_dropped);
    cJSON_AddNumberToObject(root, "tool_slots", (double)METRICS_MAX_TOOLS);

    cJSON *tarr = cJSON_CreateArray();
    for (int i = 0; i < m.tool_count; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", m.tools[i].name);
        cJSON_AddNumberToObject(t, "calls", (double)m.tools[i].calls);
        cJSON_AddNumberToObject(t, "errors", (double)m.tools[i].errors);
        cJSON_AddNumberToObject(t, "tool_ms", (double)m.tools[i].tool_ms);
        cJSON_AddItemToArray(tarr, t);
    }
    cJSON_AddItemToObject(root, "tools", tarr);

    /*
     * Tokens and cost, which are keyed differently from everything above.
     *
     * The counters live in shared memory and are keyed by agent id. Usage is
     * written to <agent_dir>/_usage.json by ai_loop and is keyed by workspace
     * and agent. Presenting them as one list would mean inventing a join that
     * does not exist: two workspaces may hold agents with the same id, and the
     * counters cannot tell them apart.
     *
     * So usage is reported only when the caller names a workspace, and it sits
     * in its own section. Without `?ws=`, `usage` is null rather than empty -
     * "you did not ask" and "there is none" are different answers, and a
     * watcher polling for a rising bill needs to know which it got.
     *
     * This also keeps the response bounded without a directory walk: one
     * workspace holds at most WORKSPACE_MAX_AGENTS agents, so the section
     * cannot grow with how many workspaces exist on disk.
     */
    char wsname[MAX_STR];
    if (!http_query_get(req->query, "ws", wsname, sizeof(wsname))) {
        cJSON_AddNullToObject(root, "usage");
    } else {
        workspace_t ws;
        if (!load_ws(wsname, &ws)) {
            /* Named a workspace that is not there: say so in the field rather
               than failing the whole route, because the counters above are
               still valid and a watcher still wants them. */
            cJSON *u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "workspace", wsname);
            cJSON_AddStringToObject(u, "error", "no such workspace");
            cJSON_AddItemToObject(root, "usage", u);
        } else {
            cJSON *u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "workspace", ws.name);

            usage_t total = {0};
            int reported = 0;
            cJSON *per = cJSON_CreateArray();

            for (int i = 0; i < ws.agent_count; i++) {
                agent_t *a = &ws.agents[i];
                if (a->type != AGENT_TYPE_AI) continue;

                usage_t uu = {0};
                char model[MAX_STR] = "";
                llm_provider_id_t prov = LLM_PROVIDER_UNKNOWN;
                /* A missing file is the normal case for an agent that has not
                   run yet. It is skipped rather than reported as zeros, so a
                   reader can tell "has not run" from "ran and cost nothing". */
                int visits = 0;
                if (!usage_read_dir(a->dir, &uu, model, sizeof(model), &prov, &visits))
                    continue;

                reported++;
                usage_add(&total, &uu);

                cJSON *e = cJSON_CreateObject();
                cJSON_AddStringToObject(e, "id", a->id);
                cJSON_AddStringToObject(e, "provider", provider_to_string(prov));
                cJSON_AddStringToObject(e, "model", model);
                cJSON_AddNumberToObject(e, "visits", (double)visits);
                cJSON_AddNumberToObject(e, "input_tokens", (double)uu.input_tokens);
                cJSON_AddNumberToObject(e, "output_tokens", (double)uu.output_tokens);
                cJSON_AddNumberToObject(e, "cache_write_tokens",
                                        (double)uu.cache_write_tokens);
                cJSON_AddNumberToObject(e, "cache_read_tokens",
                                        (double)uu.cache_read_tokens);
                cJSON_AddNumberToObject(e, "cost_micro_usd", (double)uu.cost_micro_usd);
                cJSON_AddItemToArray(per, e);
            }

            cJSON_AddNumberToObject(u, "agents_reporting", (double)reported);
            cJSON_AddNumberToObject(u, "agents_in_workspace", (double)ws.agent_count);

            cJSON *tot = cJSON_CreateObject();
            cJSON_AddNumberToObject(tot, "input_tokens", (double)total.input_tokens);
            cJSON_AddNumberToObject(tot, "output_tokens", (double)total.output_tokens);
            cJSON_AddNumberToObject(tot, "cache_write_tokens",
                                    (double)total.cache_write_tokens);
            cJSON_AddNumberToObject(tot, "cache_read_tokens",
                                    (double)total.cache_read_tokens);
            cJSON_AddNumberToObject(tot, "cost_micro_usd", (double)total.cost_micro_usd);
            cJSON_AddItemToObject(u, "totals", tot);

            cJSON_AddItemToObject(u, "agents", per);
            cJSON_AddItemToObject(root, "usage", u);
        }
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) { http_res_error(res, 500, "out of memory"); return; }

    http_res_static(res, 200, "application/json; charset=utf-8", out, strlen(out));
    res->body_is_heap = 1;
}

/*
 * GET /healthz - liveness.
 *
 * Deliberately the dullest route in the file: no state, no filesystem, no
 * locks, nothing that can be slow or fail. The answer to "are you alive" has to
 * be answerable by a server that is in trouble, so anything it depends on is
 * something that can make it lie.
 *
 * The version and the contract are here because ops serves its own copy of the
 * UI and has to refuse to run against an engine whose contract it does not
 * speak - better one refusal at startup than a field that moved.
 */
static void route_healthz(const http_req_t *req, http_res_t *res) {
    (void)req;
    char json[256];
    snprintf(json, sizeof(json),
             "{\"status\":\"ok\",\"version\":\"%s\",\"contract\":%d}",
             PIXELGO_VERSION, WEB_API_CONTRACT_VERSION);
    http_res_json(res, 200, json);
}

/*
 * GET /readyz - does the server take new work?
 *
 * Answers 200 in both cases, with `ready` saying which, as docs/API.md
 * specifies. Not 503: ops reads the field, and a status code that says "server
 * error" for a server that is deliberately draining would be the wrong word for
 * a correct state.
 *
 * On draining, note what this can and cannot see. A drain closes the listening
 * sockets first (see shutdown.h), so a connection that arrives afterwards is
 * refused by the kernel and never reaches this code - for ops, a refused
 * connection IS the signal, and it is unambiguous. This branch covers the
 * narrower case where the signal reached this process before it was forked,
 * which is what a terminal Ctrl+C does to the whole process group.
 *
 * So the branch that earns its place is the other one. A jobs directory that
 * cannot be written to is a server that is healthy, reachable, and unable to do
 * the only thing it exists for, and nothing else would tell you.
 *
 * Every reason is a fixed string, so none of this needs JSON escaping. Keep it
 * that way: the moment a reason carries a path or an errno, it needs escaping,
 * and this route must not be the one that gets that wrong.
 */
static void route_readyz(const http_req_t *req, http_res_t *res) {
    (void)req;
    const char *reason = NULL;

    if (shutdown_requested())
        reason = "shutting down: draining the running jobs";
    else if (!jobs_writable())
        reason = "the jobs directory is missing or not writable";

    char json[256];
    if (reason)
        snprintf(json, sizeof(json), "{\"ready\":false,\"reason\":\"%s\"}", reason);
    else
        snprintf(json, sizeof(json), "{\"ready\":true,\"reason\":\"\"}");

    http_res_json(res, 200, json);
}

/* --- the route table --- */

/* Adapters for the routes whose handlers take no request. */
static void route_index(const http_req_t *req, http_res_t *res) {
    (void)req;
    http_res_static(res, 200, "text/html; charset=utf-8",
                    WEB_INDEX_HTML, strlen(WEB_INDEX_HTML));
}
static void route_workspaces_list_r(const http_req_t *req, http_res_t *res) {
    (void)req; route_workspaces_list(res);
}
static void route_flows_list_r(const http_req_t *req, http_res_t *res) {
    (void)req; route_flows_list(res);
}
static void route_limits_r(const http_req_t *req, http_res_t *res) {
    (void)req; route_limits(res);
}
static void route_metrics_r(const http_req_t *req, http_res_t *res) {
    route_metrics(req, res);
}

#define CT_JSON "application/json; charset=utf-8"
#define CT_HTML "text/html; charset=utf-8"
#define CT_TEXT "text/plain; charset=utf-8"

/*
 * Every route, once. The maximum sizes are not guesses: each JSON route
 * already serializes into a fixed buffer, and the number here is that buffer
 * (or a small ceiling for routes that only ever answer {"ok":true} or an
 * error, whose body is at most ~1.2KB - see http_res_error). The two routes
 * that had no bound are bounded here: the UI page, and data-edit-source.
 * Keep this table and docs/API.md in step - t_api_contract checks it.
 */
#define SMALL 4096
static const web_route_t ROUTES[] = {
    { "GET",  "/",                               CT_HTML, 1048576,              route_index },
    { "GET",  "/index.html",                     CT_HTML, 1048576,              route_index },
    { "GET",  "/api/logs",                       CT_JSON, 131072,               route_logs },
    { "GET",  "/healthz",                        CT_JSON, SMALL,                route_healthz },
    { "GET",  "/readyz",                         CT_JSON, SMALL,                route_readyz },
    { "GET",  "/api/workspaces",                 CT_JSON, 16384,                route_workspaces_list_r },
    { "POST", "/api/workspaces",                 CT_JSON, SMALL,                route_workspace_create },
    { "GET",  "/api/agents",                     CT_JSON, 32768,                route_agents_list },
    { "POST", "/api/agents",                     CT_JSON, SMALL,                route_agent_create },
    { "POST", "/api/chat",                       CT_JSON, SMALL,                route_chat },
    { "GET",  "/api/history",                    CT_JSON, 131072,               route_history_get },
    { "POST", "/api/history/reset",              CT_JSON, SMALL,                route_history_reset },
    { "GET",  "/api/limits",                     CT_JSON, SMALL,                route_limits_r },
    { "GET",  "/api/metrics",                    CT_JSON, 65536,                route_metrics_r },
    { "GET",  "/api/flows",                      CT_JSON, 8192,                 route_flows_list_r },
    { "POST", "/api/flows",                      CT_JSON, SMALL,                route_flow_save },
    { "POST", "/api/flow/diagram",               CT_JSON, 16384,                route_flow_diagram },
    { "POST", "/api/flow/graph",                 CT_JSON, 32768,                route_flow_graph },
    { "POST", "/api/flow/run",                   CT_JSON, SMALL,                route_flow_run },
    { "GET",  "/api/jobs",                       CT_JSON, JOBS_LIST_MAX,         route_jobs_list },
    { "GET",  "/api/jobs/{id}",                  CT_JSON, JOB_RESULT_MAX + 2048, route_job_get },
    { "GET",  "/api/jobs/{id}/events",           CT_JSON, 131072,               route_job_events },
    { "GET",  "/api/jobs/{id}/data-edit-source", CT_TEXT, DATA_EDIT_SOURCE_MAX, route_job_data_edit_source },
    { "POST", "/api/jobs/{id}/approve",          CT_JSON, SMALL,                route_job_approve },
    { "POST", "/api/jobs/{id}/data-edit",        CT_JSON, SMALL,                route_job_data_edit_decision },
};
#undef SMALL

const web_route_t *web_routes(size_t *count) {
    if (count) *count = sizeof(ROUTES) / sizeof(ROUTES[0]);
    return ROUTES;
}

/*
 * Matches a path against a pattern. Literal characters must match exactly;
 * "{id}" matches one job id: 1 to JOB_ID_LEN-1 letters or digits (generated
 * ids are hex). Nothing else is accepted - no prefixes, no trailing parts, no
 * '/' or '.' inside the id - so "/api/jobs/abc/events-anything" matches no
 * route at all.
 */
static int path_matches(const char *pattern, const char *path) {
    const char *p = pattern, *s = path;
    while (*p) {
        if (strncmp(p, "{id}", 4) == 0) {
            size_t n = 0;
            while ((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'z') ||
                   (s[n] >= 'A' && s[n] <= 'Z'))
                n++;
            if (n == 0 || n >= JOB_ID_LEN) return 0;
            s += n;
            p += 4;
            continue;
        }
        if (*p != *s) return 0;
        p++; s++;
    }
    return *s == 0;
}

void web_handler(const http_req_t *req, http_res_t *res) {
    size_t n;
    const web_route_t *routes = web_routes(&n);
    int path_known = 0;

    for (size_t i = 0; i < n; i++) {
        if (!path_matches(routes[i].pattern, req->path)) continue;
        path_known = 1;
        if (strcmp(routes[i].method, req->method) != 0) continue;

        routes[i].fn(req, res);

        /*
         * The contract's size cap, enforced for every route in one place. The
         * handlers are already bounded, so this should never fire; if a
         * future change breaks that, the client gets a clear error instead of
         * a body larger than the contract promised.
         */
        if (res->body_len > routes[i].max_bytes) {
            LOG_E("web: %s %s produced %zu bytes, over its contract maximum of %zu",
                  req->method, routes[i].pattern, res->body_len, routes[i].max_bytes);
            if (res->body_is_heap && res->body) free(res->body);
            res->body = NULL;
            res->body_len = 0;
            res->body_is_heap = 0;
            http_res_error(res, 500, "response exceeds the contract maximum");
        }
        return;
    }

    if (path_known) http_res_error(res, 405, "method not allowed");
    else            http_res_error(res, 404, "no such route");
}
