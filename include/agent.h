#ifndef AGENT_H
#define AGENT_H

#include <sys/types.h>

#define MAX_TOOLS 16
#define MAX_ALLOWLIST 16
#define MAX_STR 256
#define MAX_PATH_LEN 512

typedef enum {
    AGENT_TYPE_WORKER,   /* generic isolated process, fixed command */
    AGENT_TYPE_AI        /* agent driven by a model via API, prompt + tools */
} agent_type_t;

/* The LLM provider of an AI agent. Each agent uses EXACTLY one.
   The API key comes from the environment, depending on the provider (see provider.c). */
typedef enum {
    LLM_PROVIDER_ANTHROPIC,
    LLM_PROVIDER_OPENAI,
    LLM_PROVIDER_GEMINI,
    LLM_PROVIDER_UNKNOWN
} llm_provider_id_t;

typedef enum {
    AGENT_STOPPED,
    AGENT_RUNNING,
    AGENT_FAILED,
    AGENT_TIMEOUT        /* force-terminated because it exceeded the time limit */
} agent_status_t;

/*
 * Resource limits applied to the agent's process (via setrlimit in the child).
 * Zero = "impose no limit" for that field (uses the system default).
 * They are common to both agent types - hence, in the base structure.
 *
 * Extensibility: when we want a new limit (e.g. number of processes), we add a
 * field here + a line in apply_rlimits() in agent_run.c + parsing in
 * workspace.c. Nothing else changes.
 */
typedef struct {
    long cpu_seconds;    /* RLIMIT_CPU - max CPU time                        */
    long mem_bytes;      /* RLIMIT_AS  - max virtual memory                  */
    long fsize_bytes;    /* RLIMIT_FSIZE - max size of a written file        */
    long timeout_seconds;/* wall-clock: the parent kills the agent after this */
} resource_limits_t;

/* Config for a worker-type agent */
typedef struct {
    char command[MAX_PATH_LEN];
    char args[MAX_TOOLS][MAX_STR]; /* we reuse MAX_TOOLS as a simple "max number of arguments" */
    int  argc;
} worker_config_t;

/*
 * Prompt caching (Anthropic only, for now - the other providers either cache
 * automatically server-side, on OpenAI, or use a different mechanism, on
 * Gemini). FOUR states, mirroring approve_data_threshold_bytes below:
 *
 *   CACHE_MODE_UNSET (0, the zero-initialized default) - no --cache flag was
 *     given for this agent. Resolved at request time (provider_resolve_cache_mode):
 *     inherits PIXELGO_CACHE_MODE from the environment if set, otherwise
 *     falls back to CACHE_MODE_AUTO - same "explicit always wins, missing
 *     flag inherits the global" rule as --data-threshold.
 *   CACHE_MODE_AUTO - pixelgo decides per request. Worth caching when there
 *     is more than one request in the conversation, because that is exactly
 *     when a cached prefix gets reused: an agent with tools almost always
 *     makes a second request (the first one is rarely the final answer), and
 *     a persisted `agent chat` already has history from earlier turns before
 *     this one even starts. An agent with no tools, asked a single one-shot
 *     question, makes exactly one request ever - marking it cacheable there
 *     is pure cost (the ~25% write surcharge) with no read to earn it back.
 *   CACHE_MODE_ON  - always mark the request cacheable, regardless.
 *   CACHE_MODE_OFF - never mark it, regardless.
 */
typedef enum {
    CACHE_MODE_UNSET = 0,
    CACHE_MODE_AUTO,
    CACHE_MODE_ON,
    CACHE_MODE_OFF
} cache_mode_t;

/* Config for an AI-type agent */
typedef struct {
    llm_provider_id_t provider;  /* anthropic / openai / gemini */
    char model[MAX_STR];
    char system_prompt[2048];
    char tools[MAX_TOOLS][MAX_STR];
    int  tool_count;
    cache_mode_t cache_mode;      /* prompt caching: auto (default) / on / off */
    char run_command_allowlist[MAX_ALLOWLIST][MAX_STR];
    int  allowlist_count;

    /*
     * The hosts the fetch tool may read from; each covers its subdomains.
     *
     * Empty = any public host, the opposite of the command allowlist above, and
     * on purpose: reading a page is not the same risk as running a program. An
     * agent that handles something private is the one that needs a list here,
     * because a URL can carry data out.
     *
     * Not the same as the proxy's list in pixelgo-ops. That one says where the
     * machine may connect; this one says where this agent may.
     */
    char fetch_hosts[MAX_ALLOWLIST][MAX_STR];
    int  fetch_host_count;

    /*
     * The only places the send tool may send to, "host" or "host:port", each
     * matched exactly. Empty = nowhere, like the command allowlist and unlike
     * fetch_hosts above: here data leaves on purpose.
     */
    char send_hosts[MAX_ALLOWLIST][MAX_STR];
    int  send_host_count;

    /*
     * Tools that require the human to approve each call before it runs.
     * Empty = the agent runs unsupervised (the previous behavior).
     *
     * Set this per agent, per tool: a reviewer that only reads files needs no
     * approval, while a coder that writes files and runs commands probably
     * does. Typically "write_file,run_command".
     */
    char approval_tools[MAX_TOOLS][MAX_STR];
    int  approval_count;

    /*
     * How many times this agent's loop may go round before it is stopped.
     *
     *   0 (the zero-initialized default) -> not specified for this agent;
     *        inherits PIXELGO_MAX_ITERATIONS, which in turn falls back to
     *        AI_LOOP_MAX_ITERATIONS. Same "explicit wins, missing inherits"
     *        rule as approve_data_threshold_bytes and cache_mode below.
     *   >0 -> this agent's limit, whatever the global says.
     *
     * TWO states here, where the data threshold has three and cache_mode has
     * four. There is no "explicitly off": an agent allowed zero iterations
     * does nothing, and an agent allowed unlimited iterations turns a stuck
     * model into an unbounded bill. Neither is a setting anybody wants, so
     * neither is spellable.
     *
     * WHY per agent at all: a node that writes one piece of text needs about
     * two iterations; a node that builds, reads the errors and fixes them may
     * need thirty. One number for both is either too high to bound the first
     * or too low to let the second finish, and in practice it gets set for the
     * second - which means the first can still run forty times, each one
     * resending a conversation that keeps growing.
     */
    int max_iterations;

    /* How much one run of this agent may spend, in micro-dollars. 0 = not given,
       it inherits PIXELGO_BUDGET; the other values are in budget.h. */
    long budget_micro_usd;

    /* ===== DATA REQUEST APPROVAL GATEWAY (NEW) ===== */
    /*
     * approve_data_threshold_bytes: THREE states, not two -
     *   -1  -> not specified for this agent; inherits PIXELGO_DATA_THRESHOLD
     *          (the global default) at the point of the check. This is the
     *          default when no --data-threshold flag is given at all.
     *    0  -> explicitly disabled ("--data-threshold off"). Overrides the
     *          global default - this agent is never checked, even if a
     *          global default is set.
     *   >0  -> an explicit threshold in bytes for this agent, overriding
     *          the global default.
     *
     * The check runs before EVERY provider call for the rest of the run,
     * not just the first one that crosses the threshold - there is no
     * separate "per request" flag because that is already the only
     * behavior this gateway has.
     */
    long approve_data_threshold_bytes;
    /* ===== END DATA APPROVAL ===== */
} ai_config_t;

typedef struct {
    char id[MAX_STR];
    char dir[MAX_PATH_LEN];       /* its own directory, sandbox root */

    /*
     * The workspace's SHARED directory (workspaces/<ws>/shared).
     * All agents in a workspace see it - this way they can work on the SAME code.
     *
     * Why it is needed: without it, each agent has its own copy of the files. A
     * reviewer checking what a coder fixed would read its own stale copy and
     * report that nothing changed -> infinite loop.
     *
     * The sandbox allows access to dir OR to shared_dir, nothing else.
     */
    char shared_dir[MAX_PATH_LEN];
    agent_type_t type;

    union {
        worker_config_t worker;
        ai_config_t ai;
    } cfg;

    /*
     * Which graph run this agent is taking part in, or empty.
     *
     * Empty is a one-shot (`agent run`) or a chat: the conversation either is
     * not kept at all or is the agent's single ongoing one.
     *
     * Set by the orchestrator for the length of one graph run. It scopes the
     * agent's conversation to that run, which is what makes a node that is
     * visited twice remember what it said the first time - a review loop where
     * the reviewer has forgotten its own objection is not a loop, it is two
     * unrelated reviews.
     *
     * Per RUN rather than for ever, because the two are different mistakes. A
     * node with no memory cannot hold a conversation. A node that remembers
     * every run it has ever taken part in brings last week's draft to today's
     * article, and the bill grows with the history.
     */
    char run_id[32];

    /* resource limits (common to both types) */
    resource_limits_t limits;

    /* runtime state */
    pid_t pid;
    agent_status_t status;
    int   exit_code;             /* the last exit code (informational)        */
    int   restart_count;         /* how many times it was restarted           */
} agent_t;

#endif
