#ifndef JOBS_H
#define JOBS_H

#include "agent.h"
#include <sys/types.h>
#include <stddef.h>

/*
 * Job system: ASYNCHRONOUS and ISOLATED running of agents.
 *
 * The problem it solves:
 *   The first version of the web server ran the agent IN THE SERVER PROCESS
 *   (ai_loop_run_capture directly in the handler). Two serious consequences:
 *     1. an agent that crashed took the server with it (the CLI does not have
 *        this problem, because there the agent runs in a fork)
 *     2. the HTTP request stayed blocked for tens of seconds while the model worked
 *
 * The solution:
 *   Each agent run becomes a JOB:
 *     - the server does fork(); the child runs the agent (isolated, with sandbox +
 *       rlimit, exactly as in the CLI) and writes the result to a file
 *     - the parent returns a job_id IMMEDIATELY (HTTP responds in milliseconds)
 *     - the client polls /api/jobs/<id> until the job is done
 *
 * Job state is kept on disk (jobs/<id>.json), NOT in memory. Why:
 *   - the child (a different process) must be able to write the result somewhere
 *     visible to the parent; memory is not shared after fork
 *   - jobs survive a server restart
 */

#define JOBS_DIR "jobs"
#define JOB_ID_LEN 32
/* Room for a graph of several agents with their whole answers. When even this is
   not enough, each text is shortened and marked - see job_start_flow. */
#define JOB_RESULT_MAX 262144

typedef enum {
    JOB_RUNNING,
    JOB_DONE,
    JOB_FAILED
} job_status_t;

/*
 * How long a job's record is kept. A hundred runs a night are a few files each,
 * so they have to go at some point; two weeks is longer than anybody is away.
 * What is older is deleted when the server starts and whenever a job starts.
 */
#define JOBS_KEEP_SECONDS (14 * 24 * 3600)

/* What there is to know about a job without reading its answer. */
typedef struct {
    char id[JOB_ID_LEN];
    job_status_t status;
    pid_t pid;                    /* the child process running the job  */
    char kind[16];                /* "chat" | "flow"                    */
    int outcome;                  /* how it ended, as in outcome.h      */
    long long started_ms;         /* unix time in milliseconds          */
    long long ended_ms;           /* 0 while it runs                    */
    long cost_micro_usd;
    char ws[MAX_STR];
    char name[MAX_STR];           /* the graph, or the agent of a chat  */
    char task[160];               /* the beginning of what was asked    */
    char error[512];              /* why it did not finish              */
} job_info_t;

typedef struct {
    char id[JOB_ID_LEN];
    job_status_t status;
    pid_t pid;
    char kind[16];
    job_info_t info;              /* the rest of what is in job_info_t  */
    char result[JOB_RESULT_MAX];  /* the agent's response / the output  */
    char error[512];
} job_t;

/* Initializes the job system (creates the directory). */
int jobs_init(void);

/*
 * Starts a chat job: fork + ai_loop in the child.
 * Returns 1 on success and writes the id into out_id. Does not block.
 */
int job_start_chat(const char *ws_name, const char *agent_id,
                   const char *message, char out_id[JOB_ID_LEN]);

/*
 * Starts a graph job: fork + orchestrator in the child. `budget` is what the
 * whole run may spend, or BUDGET_UNSET - see budget.h.
 */
int job_start_flow(const char *ws_name, const char *flow_file,
                   const char *task, long budget, char out_id[JOB_ID_LEN]);

/* Reads a job's state from disk. Returns 1 if the job exists.
   If the child process has terminated but the file still says RUNNING (the child
   died abruptly), marks the job as FAILED. */
int job_get(const char *id, job_t *out);

/*
 * Every job on disk, newest first. Returns an allocated array (free() it) and
 * its length in `count`; NULL when there are none. A job whose process has died
 * is reported as failed, like job_get() does.
 */
job_info_t *jobs_list(int *count);

/* Deletes old jobs (cleanup). Returns how many it deleted. */
int jobs_cleanup(int max_age_seconds);

/*
 * Whether a job can be created at all: the jobs directory exists and this
 * process can write into it. Reported by GET /readyz, because a server that
 * accepts work it cannot record is not ready even though it is healthy.
 */
int jobs_writable(void);

/*
 * Fills `out` with the pids of the jobs still marked running whose process is
 * actually alive, and returns how many it wrote (at most `max`).
 *
 * The server needs this at shutdown. A job is forked by the connection child,
 * so the server is its GRANDparent and never held its pid - the job files in
 * jobs/ are the only place that does. See src/web/jobs.c for why this does not
 * go through job_get().
 */
int jobs_list_running(pid_t *out, int max);

/* The ABSOLUTE path to a job's event journal (jobs/<id>.events).
   Absolute because the job chdirs into sandboxes. Returns 1 on success. */
int jobs_events_path(const char *job_id, char *out, size_t out_size);

/* Where the human's approval decision is written (jobs/<id>.approval).
   The agent polls this file while it is blocked waiting for you. */
int jobs_approval_path(const char *job_id, char *out, size_t out_size);

/* Same idea as jobs_approval_path, for the editable-approval feature
   (data_edit_wait in events.c): jobs/<id>.data_edit carries the decision
   (allow/deny + the final text), jobs/<id>.data_edit_src carries the
   original text being offered for editing, which the browser fetches
   separately since it can be large. */
int jobs_data_edit_path(const char *job_id, char *out, size_t out_size);
int jobs_data_edit_source_path(const char *job_id, char *out, size_t out_size);

#endif
