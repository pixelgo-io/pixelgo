#ifndef METRICS_H
#define METRICS_H

#include <stddef.h>

/*
 * Counters a watcher can read, so that a run going wrong is noticed before the
 * bill is.
 *
 * WHY: a run that has gone wrong looks, from outside, exactly like one that has
 * not. An agent repeating the same tool call forever, collecting sandbox
 * refusals, failing the same command twenty times - all of it is already
 * happening in numbers pixelgo has and throws away. A LOG_W is not a number: a
 * watcher that greps log lines breaks the first time somebody rewords a
 * message, and the whole point is to be told something while nobody is
 * watching.
 *
 * WHY SHARED MEMORY, and this is the part that decides the design: the server
 * forks per connection (http_server.c), the connection child forks per job
 * (jobs.c), and the job child forks the agent (agent_run.c). A counter in the
 * agent's heap is invisible to the process that serves the route. So the
 * counters live in one anonymous MAP_SHARED mapping, created before the accept
 * loop; every descendant inherits it, and increments are atomic because
 * several of them run at once.
 *
 * A process that never calls metrics_init() still works: every increment is a
 * no-op and the snapshot reads zeroes. "pixelgo run" one-shot does not need
 * counters, and it must not crash for lack of them.
 *
 * NOT a time series. Monotonic counters since the process started, and whoever
 * polls can subtract two snapshots - which is what a rate is. Keeping history
 * here would be pixelgo growing a database it has no use for.
 *
 * NOT thresholds and NOT alerting. What counts as abnormal is a judgement, and
 * it belongs outside: the engine reports, the watcher decides.
 */

/*
 * How many agents are tracked separately.
 *
 * Fixed, like the live-pid table in agent_run.c, because the mapping is sized
 * once before any fork and cannot grow afterwards. Past this, calls still count
 * in the totals and lose their per-agent breakdown - stated here because the
 * route says so too, rather than silently dropping them.
 */
#define METRICS_MAX_AGENTS 32

/* Characters kept of an agent id. Longer ids are truncated for the breakdown
   and are still correct in the totals. */
#define METRICS_ID_MAX 64

/*
 * How many tools are tracked separately.
 *
 * There are five today. MCP (#53) will add more, from servers nobody has
 * written yet, so this is sized for that rather than for the registry as it
 * stands. Past it, calls still count in the totals and lose their per-tool
 * line, the same way agents do.
 */
#define METRICS_MAX_TOOLS 24

/* Characters kept of a tool name. */
#define METRICS_TOOL_NAME_MAX 32

/*
 * How many recent call hashes are remembered per agent, for the repeat count.
 *
 * Small on purpose. A loop is a call repeated within a few turns; a call that
 * comes back after fifty others is a conversation returning to a subject, which
 * is not what this counts. Sixteen catches the former and ignores the latter.
 */
#define METRICS_RECENT_CALLS 16

/* One agent's counters. */
typedef struct {
    char id[METRICS_ID_MAX];

    long tool_calls;        /* every call that reached tool_dispatch           */
    long tool_errors;       /* of those, the ones that came back ok = 0        */
    long sandbox_refusals;  /* a path that resolved outside the sandbox        */
    long repeated_calls;    /* same tool, same input, seen again recently      */
    long tool_ms;           /* wall time spent inside this agent's tool calls  */

    long approval_waits;    /* times this agent stopped to ask a person        */
    long approvals_denied;  /* of those, the ones that came back refused       */
    long approval_wait_ms;  /* wall time spent waiting for an answer           */
} metrics_agent_t;

/*
 * One tool's counters.
 *
 * WHY per tool as well as per agent: they answer different questions. Per
 * agent says which part of a graph is in trouble. Per tool says what kind of
 * trouble - twenty run_command failures is a build that will not build, twenty
 * read_file failures is an agent looking for something that is not there, and
 * the per-agent number cannot tell those apart.
 */
typedef struct {
    char name[METRICS_TOOL_NAME_MAX];

    long calls;
    long errors;
    long tool_ms;           /* wall time spent inside calls to this tool       */
} metrics_tool_t;

/* The whole snapshot, as a reader sees it. */
typedef struct {
    /* Whether the shared mapping exists at all. 0 means every number below is
       a zero that was never counted, which a reader must be able to tell from
       a zero that was. */
    int enabled;

    long started_unix;      /* when metrics_init ran, for an uptime           */
    long uptime_seconds;

    long tool_calls;
    long tool_errors;
    long sandbox_refusals;
    long repeated_calls;

    /*
     * Wall time spent inside tool calls, in milliseconds.
     *
     * Not the run's duration: an agent waiting on the provider, or on a person
     * to approve something, is not counted here. This is time spent doing, and
     * comparing it against how long the run has actually taken is how you tell
     * a slow tool from a slow model.
     */
    long tool_ms;

    /*
     * Approvals.
     *
     * An agent blocked on a decision nobody is making looks, from outside,
     * exactly like an agent doing slow work: no errors, no refusals, and the
     * clock running. These three are what tell them apart.
     *
     * A denial includes the case where there was nobody to ask: an agent
     * configured to need approval is denied rather than let through when
     * neither the browser nor a terminal is available. That is the right
     * behaviour and it is also invisible, so it is counted here.
     */
    long approval_waits;
    long approvals_denied;
    long approval_wait_ms;

    /* Agents that asked for a slot and did not get one, because the table was
       full. Their calls are in the totals above. Reported so that a breakdown
       which does not add up to the total says why. */
    long agents_dropped;

    /* The same, for the tool table. */
    long tools_dropped;

    int             agent_count;
    metrics_agent_t agents[METRICS_MAX_AGENTS];

    int             tool_count;
    metrics_tool_t  tools[METRICS_MAX_TOOLS];
} metrics_snapshot_t;

/*
 * Creates the shared mapping. Called once, in the server process, before the
 * accept loop and therefore before any fork.
 *
 * Returns 0 on success and -1 if the mapping could not be made, in which case
 * the counters stay disabled and the server runs exactly as it did before.
 * Failing to count is not a reason to refuse to serve.
 */
int metrics_init(void);

/* Releases the mapping. Called in the server process on shutdown. */
void metrics_shutdown(void);

/*
 * Records one tool call.
 *
 * Called from tool_dispatch, the one place a tool executes, with the result's
 * ok flag and a hash of the call. The hash is what makes a repeat detectable;
 * pass 0 if there is none and the repeat check is skipped.
 *
 * `tool_name` may be NULL, in which case the call counts in the totals and in
 * the agent's line but gets no per-tool line. `duration_ms` is the wall time
 * the call took; pass 0 if it was not measured.
 */
void metrics_tool_call(const char *agent_id, const char *tool_name, int ok,
                       unsigned long long call_hash, long duration_ms);

/*
 * Records one sandbox refusal.
 *
 * Called at each refusal site rather than centrally, because only the site
 * knows both the agent and the fact. sandbox_resolve_path_ex knows the fact and
 * not the agent; tool_dispatch knows the agent and would have to recognise the
 * refusal by its message, which breaks the first time somebody rewords it.
 */
void metrics_sandbox_refusal(const char *agent_id);

/*
 * Records one wait for a person's approval.
 *
 * `granted` is the answer, `duration_ms` how long it took to arrive. A wait
 * that ended because nobody could be asked counts as denied and as a wait,
 * because from the run's side both cost time and both stopped the work.
 */
void metrics_approval_wait(const char *agent_id, int granted, long duration_ms);

/* Fills out with the current values. Safe with the counters disabled: out is
   zeroed and out->enabled is 0. */
void metrics_read(metrics_snapshot_t *out);

/*
 * The hash of a tool call: the tool's name and its input, together.
 *
 * The same FNV-1a that history.c computes for compaction, exposed because the
 * repeat count needs exactly it. history.c could already tell that a call is a
 * repeat, and threw the fact away.
 */
unsigned long long metrics_call_hash(const char *tool_name, const char *input_json);

#endif
