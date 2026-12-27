#include "jobs.h"
#include "agent_run.h"
#include "budget.h"
#include "handoff.h"
#include "outcome.h"
#include "workspace.h"
#include "ai_loop.h"
#include "flow.h"
#include "orchestrator.h"
#include "tools.h"
#include "json_util.h"
#include "usage.h"
#include "events.h"
#include "provider.h"
#include "shutdown.h"
#include "log.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#define BASE_DIR "workspaces"

/* --- on-disk state helpers --- */

/*
 * The ABSOLUTE path to jobs/. Essential: the child chdir()s into the agent's
 * sandbox, so a relative path "jobs/x.json" would write into the agent's
 * directory, not the server's. We resolve it once, at init.
 */
static char g_jobs_dir[MAX_PATH_LEN] = "";

static void job_path(const char *id, char *out, size_t out_size) {
    snprintf(out, out_size, "%s/%s.json", g_jobs_dir, id);
}

/* Generates a unique id (timestamp + pid + counter). */
static void generate_id(char out[JOB_ID_LEN]) {
    static int counter = 0;
    snprintf(out, JOB_ID_LEN, "%lx%x%x",
             (unsigned long)time(NULL), (unsigned)getpid(), (unsigned)(counter++));
}

static long long unix_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* Writes the job's state to disk (atomic: write temp + rename, so the parent does
   not read a half-written file). */
static int job_write(const job_t *job) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", job->id);
    cJSON_AddStringToObject(o, "status",
        job->status == JOB_RUNNING ? "running" :
        job->status == JOB_DONE    ? "done" : "failed");
    cJSON_AddNumberToObject(o, "pid", job->pid);
    cJSON_AddStringToObject(o, "kind", job->kind);
    const job_info_t *in = &job->info;
    cJSON_AddNumberToObject(o, "outcome", in->outcome);
    cJSON_AddNumberToObject(o, "started_ms", (double)in->started_ms);
    cJSON_AddNumberToObject(o, "ended_ms", (double)in->ended_ms);
    cJSON_AddNumberToObject(o, "cost_micro_usd", (double)in->cost_micro_usd);
    cJSON_AddStringToObject(o, "ws", in->ws);
    cJSON_AddStringToObject(o, "name", in->name);
    cJSON_AddStringToObject(o, "task", in->task);
    cJSON_AddStringToObject(o, "error", job->error);
    /* Last, because it is large: read_info() stops here. */
    cJSON_AddStringToObject(o, "result", job->result);

    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!text) return 0;

    char tmp[MAX_PATH_LEN + 64], final[MAX_PATH_LEN + 64];
    snprintf(tmp, sizeof(tmp), "%s/%s.tmp", g_jobs_dir, job->id);
    job_path(job->id, final, sizeof(final));

    FILE *f = fopen(tmp, "w");
    if (!f) { free(text); return 0; }
    fputs(text, f);
    fclose(f);
    free(text);

    /* rename is atomic on the same filesystem */
    if (rename(tmp, final) != 0) {
        remove(tmp);
        return 0;
    }
    return 1;
}

int jobs_init(void) {
    if (g_jobs_dir[0]) return 1;   /* already initialized */

    struct stat st;
    if (stat(JOBS_DIR, &st) != 0) {
        if (mkdir(JOBS_DIR, 0755) != 0 && errno != EEXIST) {
            LOG_E("jobs: cannot create directory '%s': %s", JOBS_DIR, strerror(errno));
            return 0;
        }
    }

    /* We resolve the absolute path NOW, while we are still in the server's
       startup directory. The child will chdir into the sandbox and would no
       longer find "jobs/" relatively. */
    if (!realpath(JOBS_DIR, g_jobs_dir)) {
        LOG_E("jobs: cannot resolve the absolute path of '%s'", JOBS_DIR);
        g_jobs_dir[0] = 0;
        return 0;
    }
    LOG_D("jobs: job directory: %s", g_jobs_dir);
    return 1;
}

/*
 * Can we actually start a job?
 *
 * Every chat and every flow run begins by writing a file in here, so a jobs
 * directory that cannot be written to means the server accepts work it will
 * then fail to record. That is a readiness question rather than a health one:
 * the process is fine, it just cannot do the thing it is for. /readyz reports
 * it, which is the only way ops finds out before submitting work.
 *
 * X_OK as well as W_OK: creating a file in a directory needs both.
 */
int jobs_writable(void) {
    if (!jobs_init()) return 0;
    return access(g_jobs_dir, W_OK | X_OK) == 0;
}

/*
 * The pids of the jobs that are still running.
 *
 * This is how the server finds its grandchildren at shutdown. A job is forked
 * by the connection child, not by the server, so the server never had its pid:
 * the only record is the one on disk. Reading it back is not elegant, and it is
 * the same registry the API already answers /api/jobs/<id> from.
 *
 * Deliberately not job_get(): that one rewrites a job file whose process has
 * died, which is a thing to do when answering a question about a job, not while
 * walking the list in order to signal it. Here a dead pid is simply skipped.
 */
int jobs_list_running(pid_t *out, int max) {
    if (!out || max <= 0) return 0;
    if (!jobs_init()) return 0;

    DIR *d = opendir(g_jobs_dir);
    if (!d) return 0;

    int found = 0;
    struct dirent *e;

    while ((e = readdir(d)) != NULL && found < max) {
        if (e->d_name[0] == '.') continue;

        /* only the state files: jobs/ also holds .events and .approval */
        const char *dot = strrchr(e->d_name, '.');
        if (!dot || strcmp(dot, ".json") != 0) continue;

        char path[MAX_PATH_LEN + 300];
        snprintf(path, sizeof(path), "%s/%s", g_jobs_dir, e->d_name);

        FILE *f = fopen(path, "r");
        if (!f) continue;

        /* We only need status and pid, both near the front of the object, so we
           read a header rather than the whole result field. */
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);

        /* Cut before "result": its text is the agent's output and could contain
           anything, including an escaped copy of the fields we match on below.
           job_write puts id, status, pid and kind ahead of it, so cutting here
           loses nothing we need. */
        char *result_key = strstr(buf, "\"result\"");
        if (result_key) *result_key = 0;

        if (!strstr(buf, "\"status\":\"running\"") &&
            !strstr(buf, "\"status\": \"running\"")) continue;

        const char *p = strstr(buf, "\"pid\":");
        if (!p) continue;
        long pid = strtol(p + 6, NULL, 10);
        if (pid <= 1) continue;
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) continue;   /* already gone */

        out[found++] = (pid_t)pid;
    }
    closedir(d);
    return found;
}

static job_status_t status_of(const cJSON *o) {
    char status[16] = "";
    json_get_string(o, "status", status, sizeof(status));
    return strcmp(status, "done") == 0   ? JOB_DONE :
           strcmp(status, "failed") == 0 ? JOB_FAILED : JOB_RUNNING;
}

static double number_of(const cJSON *o, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

/* The fields of a job's file that are not its answer. */
static void info_of(const cJSON *o, job_info_t *in) {
    memset(in, 0, sizeof(*in));
    json_get_string(o, "id", in->id, sizeof(in->id));
    json_get_string(o, "kind", in->kind, sizeof(in->kind));
    in->status = status_of(o);
    in->pid = (pid_t)number_of(o, "pid");
    in->outcome = (int)number_of(o, "outcome");
    /* written by a version that did not know how it ended */
    if (in->status == JOB_FAILED && in->outcome == RUN_OK) in->outcome = RUN_FAILED;
    in->started_ms = (long long)number_of(o, "started_ms");
    in->ended_ms = (long long)number_of(o, "ended_ms");
    in->cost_micro_usd = (long)number_of(o, "cost_micro_usd");
    json_get_string(o, "ws", in->ws, sizeof(in->ws));
    json_get_string(o, "name", in->name, sizeof(in->name));
    json_get_string(o, "task", in->task, sizeof(in->task));
    json_get_string(o, "error", in->error, sizeof(in->error));
}

/* Reads those fields without the answer, which may be a hundred times larger. */
static int read_info(const char *path, job_info_t *in) {
    char *head = handoff_read(path, 16 * 1024, NULL);
    if (!head) return 0;
    /* A quote inside a value is always escaped, so this is the key itself. */
    char *result = strstr(head, ",\"result\":\"");
    if (result) { result[0] = '}'; result[1] = 0; }
    cJSON *o = cJSON_Parse(head);
    free(head);
    if (!o) return 0;

    info_of(o, in);
    cJSON_Delete(o);

    if (!in->started_ms) {
        struct stat st;
        if (stat(path, &st) == 0) in->started_ms = (long long)st.st_mtime * 1000;
    }
    return in->id[0] != 0;
}

/* Newest first; the id decides between two of the same millisecond. */
static int newest_first(const void *x, const void *y) {
    const job_info_t *a = x, *b = y;
    if (a->started_ms != b->started_ms) return a->started_ms < b->started_ms ? 1 : -1;
    return strcmp(b->id, a->id);
}

job_info_t *jobs_list(int *count) {
    *count = 0;
    if (!jobs_init()) return NULL;
    DIR *d = opendir(g_jobs_dir);
    if (!d) return NULL;

    job_info_t *list = NULL;
    int n = 0, room = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *dot = strrchr(e->d_name, '.');
        if (e->d_name[0] == '.' || !dot || strcmp(dot, ".json") != 0) continue;

        if (n == room) {
            int more = room ? room * 2 : 64;
            job_info_t *bigger = realloc(list, (size_t)more * sizeof(*list));
            if (!bigger) { LOG_E("jobs: out of memory listing the jobs"); break; }
            list = bigger;
            room = more;
        }
        char path[MAX_PATH_LEN + 300];
        snprintf(path, sizeof(path), "%s/%s", g_jobs_dir, e->d_name);
        if (!read_info(path, &list[n])) continue;

        if (list[n].status == JOB_RUNNING && list[n].pid > 0 &&
            kill(list[n].pid, 0) != 0 && errno == ESRCH) {
            job_t *dead = malloc(sizeof(*dead));   /* job_get() writes down that it died */
            if (dead && job_get(list[n].id, dead)) read_info(path, &list[n]);
            free(dead);
        }
        n++;
    }
    closedir(d);
    if (n == 0) { free(list); return NULL; }
    qsort(list, (size_t)n, sizeof(*list), newest_first);
    *count = n;
    return list;
}

int job_get(const char *id, job_t *out) {
    /* safe id: no '/' or '..' (would read files outside jobs/) */
    if (!id || !id[0] || strchr(id, '/') || strstr(id, "..")) return 0;

    if (!jobs_init()) return 0;

    char path[MAX_PATH_LEN + 64];
    job_path(id, path, sizeof(path));

    /* Whole, whatever its size: the result is JSON inside JSON, so the file is
       larger than the result it holds by every quote that had to be escaped. */
    char *buf = handoff_read(path, SIZE_MAX / 2, NULL);
    if (!buf) return 0;
    cJSON *o = cJSON_Parse(buf);
    free(buf);
    if (!o) return 0;

    memset(out, 0, sizeof(*out));
    json_get_string(o, "id", out->id, sizeof(out->id));
    json_get_string(o, "kind", out->kind, sizeof(out->kind));
    json_get_string(o, "result", out->result, sizeof(out->result));
    json_get_string(o, "error", out->error, sizeof(out->error));

    info_of(o, &out->info);
    out->status = out->info.status;
    out->pid = out->info.pid;
    cJSON_Delete(o);

    /*
     * If the file says RUNNING, we check that the process is really still alive.
     * A child that crashed (segfault, OOM-kill) did not get to write the result -
     * without this check, the job would stay "running" forever.
     */
    if (out->status == JOB_RUNNING && out->pid > 0) {
        if (kill(out->pid, 0) != 0 && errno == ESRCH) {
            out->status = JOB_FAILED;
            out->info.outcome = RUN_FAILED;
            out->info.ended_ms = unix_ms();
            snprintf(out->error, sizeof(out->error),
                     "the job process terminated unexpectedly (crash?)");
            job_write(out);   /* persist the outcome */
            LOG_W("jobs: job %s died without writing a result", out->id);
        }
    }
    return 1;
}

/* --- starting jobs (fork) --- */

/* The common part: creates the job, marks it RUNNING, forks.
   Returns: 0 in the CHILD (which must do the work), 1 in the PARENT (success),
   -1 on error. */
static int job_fork(const char *kind, const char *ws, const char *name, const char *task,
                    job_t *job, char out_id[JOB_ID_LEN]) {
    if (!jobs_init()) return -1;
    jobs_cleanup(JOBS_KEEP_SECONDS);

    memset(job, 0, sizeof(*job));
    generate_id(job->id);
    snprintf(job->kind, sizeof(job->kind), "%s", kind);
    job->status = JOB_RUNNING;
    job->pid = 0;
    job->info.started_ms = unix_ms();
    snprintf(job->info.ws, sizeof(job->info.ws), "%s", ws);
    snprintf(job->info.name, sizeof(job->info.name), "%s", name);
    char *start = strndup(task ? task : "", sizeof(job->info.task));
    if (start) {
        handoff_cut(start, sizeof(job->info.task) - 1);   /* not inside a character */
        snprintf(job->info.task, sizeof(job->info.task), "%s", start);
        free(start);
    }

    /* we write the initial state BEFORE the fork, so it exists as soon as the
       parent returns the id to the client */
    if (!job_write(job)) return -1;

    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    if (pid < 0) {
        LOG_E("jobs: fork failed: %s", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* --- CHILD: runs the job isolated --- */
        /* We reset SIGCHLD: we inherit the server's handler, which would steal our
           children (the agents, and further down run_command's processes). */
        signal(SIGCHLD, SIG_DFL);

        /*
         * Shutdown handlers, WITH SA_RESTART.
         *
         * The job is not in its own process group, so a terminal Ctrl+C reaches
         * it directly, and until now the default disposition applied: the job
         * died on the spot and left its agents - which ARE in their own groups -
         * running. With a handler it drains instead, stopping what it started.
         *
         * SA_RESTART, unlike the server: this process spends its time inside
         * waitpid() and read(), where an EINTR reads as the agent having failed.
         * The flag plus the sinks are what it needs; interrupting its syscalls
         * would only corrupt the diagnosis. See shutdown.h.
         */
        shutdown_install_handlers(0);

        /* The child writes its own pid. When the parent did, a job that was over
           quickly had its result overwritten with "running". */
        job->pid = getpid();
        job_write(job);
        return 0;
    }

    /* --- PARENT: we return immediately --- */
    snprintf(out_id, JOB_ID_LEN, "%s", job->id);
    LOG_I("jobs: started job %s (%s), pid=%d", job->id, kind, (int)pid);
    return 1;
}

/* The child finishes the job: writes the result and exits. Does NOT return. */
static void job_finish_child(job_t *job, int outcome, const char *result, const char *err) {
    int ok = outcome == RUN_OK;
    job->status = ok ? JOB_DONE : JOB_FAILED;
    job->info.outcome = outcome;
    job->info.ended_ms = unix_ms();
    if (result) snprintf(job->result, sizeof(job->result), "%s", result);
    if (err)    snprintf(job->error, sizeof(job->error), "%s", err);
    job_write(job);

    fflush(stdout);
    fflush(stderr);
    _exit(ok ? 0 : 1);
}

int job_start_chat(const char *ws_name, const char *agent_id,
                   const char *message, char out_id[JOB_ID_LEN]) {
    job_t job;
    int r = job_fork("chat", ws_name, agent_id, message, &job, out_id);
    if (r < 0) return 0;
    if (r == 1) return 1;   /* parent: done */

    /* --- from here on it is the CHILD --- */

    char ws_path[MAX_PATH_LEN];
    snprintf(ws_path, sizeof(ws_path), "%s/%s", BASE_DIR, ws_name);

    workspace_t ws;
    if (!workspace_load(&ws, ws_path))
        job_finish_child(&job, RUN_FAILED, "", "no such workspace");

    agent_t *agent = workspace_find_agent(&ws, agent_id);
    if (!agent)
        job_finish_child(&job, RUN_FAILED, "", "no such agent");
    if (agent->type != AGENT_TYPE_AI)
        job_finish_child(&job, RUN_FAILED, "", "chat requires an AI agent");

    /* Sandbox: we enter the agent's directory, exactly as in the CLI (agent_start).
       We make the path ABSOLUTE first, so the tools' sandbox and history work
       correctly after chdir (agent->dir is relative otherwise). */
    char abs_dir[MAX_PATH_LEN];
    if (realpath(agent->dir, abs_dir))
        snprintf(agent->dir, MAX_PATH_LEN, "%s", abs_dir);

    char abs_shared[MAX_PATH_LEN];
    if (agent->shared_dir[0] && realpath(agent->shared_dir, abs_shared))
        snprintf(agent->shared_dir, MAX_PATH_LEN, "%s", abs_shared);

    /* We work in the SHARED directory (that is where the code is). The agent's
       private files are written through absolute paths into agent->dir. */
    const char *workdir = agent->shared_dir[0] ? agent->shared_dir : agent->dir;

    usage_load_prices();   /* before we move away from pricing.conf */
    if (chdir(workdir) != 0)
        job_finish_child(&job, RUN_FAILED, "", "cannot enter the working directory");

    /* We are in the agent's sandbox, so the relative paths in ai_loop
       (_history.json, _output.txt) work correctly. The job state is written via
       g_jobs_dir, which is ABSOLUTE - so the chdir does not matter. */

    /* The journal doubles as the approval channel: without it, an agent that
       needs approval would have nowhere to ask and would deny itself. */
    char evpath[1024];
    if (jobs_events_path(job.id, evpath, sizeof(evpath)))
        setenv("PIXELGO_EVENTS_FILE", evpath, 1);

    /* Half, so that a reply full of quotes still fits once they are escaped. */
    static char reply[JOB_RESULT_MAX / 2];
    int rc = ai_loop_run_capture(agent, message, 1, reply, sizeof(reply));

    usage_t used = {0};
    if (usage_read_dir(agent->dir, &used, NULL, 0, NULL, NULL))
        job.info.cost_micro_usd = used.cost_micro_usd;

    if (rc == 0)
        job_finish_child(&job, RUN_OK, reply, "");
    else
        job_finish_child(&job, rc, "", reply[0] ? reply :
            "the model call failed (check the API key and the log)");

    _exit(1);   /* not reached */
}

int job_start_flow(const char *ws_name, const char *flow_file,
                   const char *task, long budget, char out_id[JOB_ID_LEN]) {
    job_t job;
    int r = job_fork("flow", ws_name, flow_file, task, &job, out_id);
    if (r < 0) return 0;
    if (r == 1) return 1;

    /* --- CHILD --- */

    char ws_path[MAX_PATH_LEN];
    snprintf(ws_path, sizeof(ws_path), "%s/%s", BASE_DIR, ws_name);

    workspace_t ws;
    if (!workspace_load(&ws, ws_path))
        job_finish_child(&job, RUN_FAILED, "", "no such workspace");

    flow_graph_t g;
    if (!flow_load(&g, flow_file))
        job_finish_child(&job, RUN_FAILED, "", "could not load the graph");
    if (!flow_validate(&g, &ws))
        job_finish_child(&job, RUN_FAILED, "", "the graph does not match the workspace");

    /* We open the event journal: the orchestrator will write to it as it runs, and
       the frontend reads it to animate the graph in real time. */
    events_open(job.id);

    /*
     * The agents run in GRANDCHILD processes (orchestrator -> fork -> agent),
     * which do not inherit an open FILE*. We pass them the path through the
     * environment; ai_loop reads it with events_open_from_env() and writes to the
     * same journal (append, so several processes can write without clobbering).
     */
    char evpath[1024];
    if (jobs_events_path(job.id, evpath, sizeof(evpath)))
        setenv("PIXELGO_EVENTS_FILE", evpath, 1);

    if (!budget_run_begin(budget_for_run(budget)))
        job_finish_child(&job, RUN_FAILED, "", "the budget of the run cannot be kept "
                         "(is PIXELGO_RUN_BUDGET an amount, like 0.50?)");
    int rc = orchestrator_run(&ws, &g, (task && task[0]) ? task : NULL);
    budget_run_end();

    events_close();

    /* we collect the output AND the cost of each node */
    cJSON *outputs = cJSON_CreateArray();
    long total_in = 0, total_out = 0, total_cost = 0;
    long total_cache_write = 0, total_cache_read = 0, total_no_cache = 0;

    for (int i = 0; i < g.node_count; i++) {
        agent_t *a = workspace_find_agent(&ws, g.nodes[i]);
        if (!a) continue;

        cJSON *no = cJSON_CreateObject();
        cJSON_AddStringToObject(no, "node", g.nodes[i]);

        char path[MAX_PATH_LEN + 16];
        size_t bytes = 0;
        snprintf(path, sizeof(path), "%s/_output.txt", a->dir);
        char *text = handoff_read(path, JOB_RESULT_MAX, &bytes);
        cJSON_AddStringToObject(no, "output", text ? text : "");
        cJSON_AddNumberToObject(no, "output_bytes", (double)bytes);
        cJSON_AddBoolToObject(no, "output_cut", text && bytes > strlen(text));
        free(text);

        char why[400];
        handoff_read_error(a->dir, why, sizeof(why));
        if (why[0]) {
            cJSON_AddStringToObject(no, "error", why);
            if (run_stopped(agent_outcome(a))) cJSON_AddTrueToObject(no, "stopped");
        }

        /* what the node cost: every visit made to it in this run */
        usage_t u = {0};
        char model[MAX_STR] = "";
        llm_provider_id_t prov = LLM_PROVIDER_UNKNOWN;
        int visits = 0;
        if (usage_read_dir(a->dir, &u, model, sizeof(model), &prov, &visits)) {
            cJSON_AddStringToObject(no, "model", model);
            cJSON_AddNumberToObject(no, "visits", (double)visits);
            cJSON_AddNumberToObject(no, "input_tokens", (double)u.input_tokens);
            cJSON_AddNumberToObject(no, "output_tokens", (double)u.output_tokens);
            cJSON_AddNumberToObject(no, "cache_write_tokens", (double)u.cache_write_tokens);
            cJSON_AddNumberToObject(no, "cache_read_tokens", (double)u.cache_read_tokens);
            cJSON_AddNumberToObject(no, "cost_micro_usd", (double)u.cost_micro_usd);

            /*
             * What this node would have cost with caching off entirely -
             * i.e. cache_write/cache_read tokens billed as plain input.
             * Computed here (server-side, where the price table lives),
             * not in the browser: the JS UI has no pricing data of its
             * own, and duplicating pricing.conf into client-side code
             * would just be a second place for prices to go stale.
             */
            if (prov != LLM_PROVIDER_UNKNOWN && model[0]) {
                long no_cache = usage_cost_micro(prov, model,
                    u.input_tokens + u.cache_write_tokens + u.cache_read_tokens,
                    u.output_tokens);
                cJSON_AddNumberToObject(no, "cost_no_cache_micro_usd", (double)no_cache);
                total_no_cache += no_cache;
            } else {
                total_no_cache += u.cost_micro_usd;   /* no price info -> assume no difference */
            }

            total_in += u.input_tokens; total_out += u.output_tokens;
            total_cost += u.cost_micro_usd;
            total_cache_write += u.cache_write_tokens;
            total_cache_read += u.cache_read_tokens;
        }
        cJSON_AddItemToArray(outputs, no);
    }

    /* We package the outputs AND the total cost. */
    cJSON *wrapper = cJSON_CreateObject();
    cJSON_AddItemToObject(wrapper, "nodes", outputs);
    cJSON_AddNumberToObject(wrapper, "total_input_tokens", (double)total_in);
    cJSON_AddNumberToObject(wrapper, "total_output_tokens", (double)total_out);
    cJSON_AddNumberToObject(wrapper, "total_cache_write_tokens", (double)total_cache_write);
    cJSON_AddNumberToObject(wrapper, "total_cache_read_tokens", (double)total_cache_read);
    cJSON_AddNumberToObject(wrapper, "total_cost_micro_usd", (double)total_cost);
    cJSON_AddNumberToObject(wrapper, "total_cost_no_cache_micro_usd", (double)total_no_cache);

    /*
     * All of it if it fits. If not, the longest texts are shortened first, each
     * one marked, until it does: one agent that wrote a book must not cost the
     * others their answer, and losing the whole result - totals included - to
     * a text that is too long would be worse than any cut.
     */
    static char result[JOB_RESULT_MAX];
    int fits = json_serialize(wrapper, result, sizeof(result));
    for (size_t limit = JOB_RESULT_MAX / 2; !fits && limit >= 64; limit /= 2) {
        cJSON *no = NULL;
        cJSON_ArrayForEach(no, outputs) {
            cJSON *out = cJSON_GetObjectItemCaseSensitive(no, "output");
            if (!cJSON_IsString(out) || strlen(out->valuestring) <= limit) continue;
            handoff_cut(out->valuestring, limit);
            cJSON_ReplaceItemInObjectCaseSensitive(no, "output_cut", cJSON_CreateTrue());
        }
        fits = json_serialize(wrapper, result, sizeof(result));
    }
    if (!fits) snprintf(result, sizeof(result), "{}");
    cJSON_Delete(wrapper);

    job.info.cost_micro_usd = total_cost;
    char why[sizeof(job.error)];
    snprintf(why, sizeof(why), "%.500s", orchestrator_why());
    job_finish_child(&job, rc, result,
                     rc == 0 ? "" : why[0] ? why : "the graph failed (see the log)");
    _exit(1);
}

int jobs_events_path(const char *job_id, char *out, size_t out_size) {
    if (!jobs_init()) return 0;
    if (!job_id || !job_id[0]) return 0;
    if (strchr(job_id, '/') || strstr(job_id, "..")) return 0;   /* safe id */

    snprintf(out, out_size, "%s/%s.events", g_jobs_dir, job_id);
    return 1;
}

int jobs_approval_path(const char *job_id, char *out, size_t out_size) {
    if (!jobs_init()) return 0;
    if (!job_id || !job_id[0]) return 0;
    if (strchr(job_id, '/') || strstr(job_id, "..")) return 0;   /* safe id */

    snprintf(out, out_size, "%s/%s.approval", g_jobs_dir, job_id);
    return 1;
}

int jobs_data_edit_path(const char *job_id, char *out, size_t out_size) {
    if (!jobs_init()) return 0;
    if (!job_id || !job_id[0]) return 0;
    if (strchr(job_id, '/') || strstr(job_id, "..")) return 0;   /* safe id */

    snprintf(out, out_size, "%s/%s.data_edit", g_jobs_dir, job_id);
    return 1;
}

int jobs_data_edit_source_path(const char *job_id, char *out, size_t out_size) {
    if (!jobs_init()) return 0;
    if (!job_id || !job_id[0]) return 0;
    if (strchr(job_id, '/') || strstr(job_id, "..")) return 0;   /* safe id */

    snprintf(out, out_size, "%s/%s.data_edit_src", g_jobs_dir, job_id);
    return 1;
}

int jobs_cleanup(int max_age_seconds) {
    if (!jobs_init()) return 0;

    DIR *d = opendir(g_jobs_dir);
    if (!d) return 0;

    time_t now = time(NULL);
    int removed = 0;
    struct dirent *e;

    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;

        char path[MAX_PATH_LEN + 300];
        snprintf(path, sizeof(path), "%s/%s", g_jobs_dir, e->d_name);

        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (now - st.st_mtime > max_age_seconds) {
            remove(path);
            removed++;
        }
    }
    closedir(d);
    return removed;
}
