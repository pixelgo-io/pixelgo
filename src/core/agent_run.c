#include "budget.h"
#include "usage.h"
#include "agent_run.h"
#include "ai_loop.h"
#include "shutdown.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/types.h>

/*
 * Which agents are alive right now, so a shutdown can reach them.
 *
 * An agent is in its own process group, so nothing above it can find it by
 * walking groups - the pid has to be remembered here, at the only level that
 * knows it. The table is read from a signal handler, so it holds plain
 * sig_atomic_t slots and the sink below touches nothing else.
 *
 * A dead agent's slot is cleared as soon as it is reaped (agent_forget). That
 * matters: pids are recycled, and a stale slot would eventually name some other
 * process group.
 */
#define AGENT_LIVE_MAX 64

static volatile sig_atomic_t g_live_pids[AGENT_LIVE_MAX];

static void live_add(pid_t pid) {
    for (int i = 0; i < AGENT_LIVE_MAX; i++) {
        if (g_live_pids[i] == 0) { g_live_pids[i] = (sig_atomic_t)pid; return; }
    }
    LOG_W("agent_start: live-agent table full, pid %d will not be signalled "
          "on shutdown", (int)pid);
}

static void live_del(pid_t pid) {
    for (int i = 0; i < AGENT_LIVE_MAX; i++) {
        if (g_live_pids[i] == (sig_atomic_t)pid) { g_live_pids[i] = 0; return; }
    }
}

/*
 * Shutdown sink: asks every live agent's GROUP to stop.
 *
 * The first call is the polite half only. Escalating to SIGKILL means waiting
 * first, and a handler cannot wait - so the ordinary escalation happens in
 * agent_wait, which notices the request and calls agent_stop (SIGTERM, grace,
 * SIGKILL, reap). This call is what makes a blocked agent return promptly so
 * that unwinding can begin at all.
 *
 * A second call means the person is not waiting for that unwinding any more
 * (shutdown.h), and this process is about to die with it - so there is no later
 * to escalate in. SIGKILL now, or the agent outlives us.
 */
static void stop_live_agents(int sig) {
    (void)sig;
    static volatile sig_atomic_t called = 0;
    int force = called;
    called = 1;

    for (int i = 0; i < AGENT_LIVE_MAX; i++) {
        pid_t pid = (pid_t)g_live_pids[i];
        if (pid > 0) kill(-pid, force ? SIGKILL : SIGTERM);
    }
}

/* The agent is gone: forget its pid in both places that track it. */
static void agent_forget(agent_t *agent) {
    if (agent->pid > 0) live_del(agent->pid);
    agent->pid = 0;
}

/* Applies the resource limits in the child process (after fork, before exec/loop).
   Only fields > 0 are enforced; 0 = keep the system default. */
static void apply_rlimits(const resource_limits_t *lim) {
    if (!lim) return;
    struct rlimit rl;

    if (lim->cpu_seconds > 0) {
        rl.rlim_cur = rl.rlim_max = (rlim_t)lim->cpu_seconds;
        if (setrlimit(RLIMIT_CPU, &rl) != 0)
            LOG_W("rlimit: RLIMIT_CPU failed: %s", strerror(errno));
    }
    if (lim->mem_bytes > 0) {
        rl.rlim_cur = rl.rlim_max = (rlim_t)lim->mem_bytes;
        if (setrlimit(RLIMIT_AS, &rl) != 0)
            LOG_W("rlimit: RLIMIT_AS failed: %s", strerror(errno));
    }
    if (lim->fsize_bytes > 0) {
        rl.rlim_cur = rl.rlim_max = (rlim_t)lim->fsize_bytes;
        if (setrlimit(RLIMIT_FSIZE, &rl) != 0)
            LOG_W("rlimit: RLIMIT_FSIZE failed: %s", strerror(errno));
    }
}

int agent_start(agent_t *agent, const char *task) {
    /* Critical: flush ANYTHING in the stdio buffer BEFORE fork(), otherwise the
       unflushed content is duplicated in the child. */
    fflush(stdout);
    fflush(stderr);

    usage_load_prices();   /* here, before the child moves into the workspace */

    LOG_I("agent_start: starting '%s' (type=%s, dir=%s)", agent->id,
          agent->type == AGENT_TYPE_WORKER ? "worker" : "ai", agent->dir);

    pid_t pid = fork();
    if (pid < 0) {
        LOG_E("agent_start: fork failed: %s", strerror(errno));
        agent->status = AGENT_FAILED;
        return -1;
    }

    if (pid == 0) {
        /* --- child process --- */
        /* Its own process group: lets us kill the whole subtree (the agent + any
           children it has) with a single kill(-pgid). */
        setpgid(0, 0);

        /*
         * BUG FIXED: the web server installs a SIGCHLD handler (a zombie reaper).
         * The agents are its GRANDCHILDREN, so they inherit the handler through
         * fork. When run_command forks, the inherited handler REAPS the child
         * before waitpid gets to it -> "No child processes" -> we report exit code
         * -1, even though the command worked perfectly.
         *
         * Symptom: gcc compiled cleanly, but the agent received "Exit code: -1
         * (command failed)" and spun in a loop.
         *
         * Fixed: we reset SIGCHLD to the default behavior. The agent reaps its own
         * children, with waitpid.
         */
        signal(SIGCHLD, SIG_DFL);

        /* We make the paths ABSOLUTE before the chdir. Otherwise, any code using
           agent->dir after the chdir (the tools' sandbox, history) would get a
           relative path that no longer resolves from the new cwd. */
        char abs_dir[MAX_PATH_LEN];
        if (realpath(agent->dir, abs_dir))
            snprintf(agent->dir, MAX_PATH_LEN, "%s", abs_dir);

        char abs_shared[MAX_PATH_LEN];
        if (agent->shared_dir[0] && realpath(agent->shared_dir, abs_shared))
            snprintf(agent->shared_dir, MAX_PATH_LEN, "%s", abs_shared);

        /*
         * The WORKING directory is the SHARED one (that is where the code all the
         * agents work on lives). The agent's private files (_history.json,
         * _output.txt) are written through absolute paths into agent->dir, so they
         * do not mix.
         *
         * If shared does not exist (an old workspace), we stay in our own dir.
         */
        const char *workdir = agent->shared_dir[0] ? agent->shared_dir : agent->dir;

        if (chdir(workdir) != 0) {
            LOG_E("agent_start(child): chdir '%s' failed: %s", workdir, strerror(errno));
            _exit(127);
        }

        apply_rlimits(&agent->limits);

        if (agent->type == AGENT_TYPE_WORKER) {
            char *argv[MAX_TOOLS + 2];
            argv[0] = agent->cfg.worker.command;
            int i;
            for (i = 0; i < agent->cfg.worker.argc; i++)
                argv[i + 1] = agent->cfg.worker.args[i];
            argv[i + 1] = NULL;

            execv(agent->cfg.worker.command, argv);
            LOG_E("agent_start(child): execv '%s' failed: %s",
                  agent->cfg.worker.command, strerror(errno));
            _exit(127);
        } else {
            const char *t = task ? task : "Default test task - replace with a real task";
            /*
             * An agent taking part in a graph run keeps its conversation for
             * the length of that run, so a node reached a second time
             * continues rather than starting over. A one-shot has no run id
             * and stays isolated, which is the behaviour `agent run` has
             * always had.
             */
            int rc = ai_loop_run_ex(agent, t, agent->run_id[0] ? 1 : 0);
            fflush(stdout);
            fflush(stderr);
            _exit(run_exit_code(rc));
        }
    }

    /* --- parent process --- */
    setpgid(pid, pid); /* here too, to avoid a race with the child */
    agent->pid = pid;
    agent->status = AGENT_RUNNING;

    /* From here on a shutdown has to be able to find this agent. Registering
       the sink here rather than at init keeps it out of processes that never
       start an agent; shutdown_register_sink is idempotent. */
    live_add(pid);
    shutdown_register_sink(stop_live_agents);
    return 0;
}

int agent_outcome(const agent_t *agent) {
    if (agent->status == AGENT_TIMEOUT) return RUN_STOPPED_BY_TIME;
    /* The codes are ours. A command that exits with one of them just failed. */
    if (agent->type == AGENT_TYPE_AI) return run_from_exit_code(agent->exit_code);
    return agent->exit_code == 0 ? RUN_OK : RUN_FAILED;
}

/* Sends a signal to the agent's whole process group. */
static void signal_group(pid_t pid, int sig) {
    if (pid > 0) kill(-pid, sig);
}

/* Waits non-blockingly for termination; returns:
    1  = it finished (status placed in *wstatus)
    0  = still running
   -1  = error
   -2  = the child is gone but somebody else reaped it (ECHILD)

 The ECHILD case is kept separate on purpose. It does NOT mean the agent
 failed - it means its exit status was consumed elsewhere, so we simply do not
 know how it ended. Treating that as failure is what made a stolen status look
 identical to a crash, and stopped graphs on nodes that had succeeded. */
static int try_reap(pid_t pid, int *wstatus) {
    pid_t r = waitpid(pid, wstatus, WNOHANG);
    if (r == pid) return 1;
    if (r == 0)   return 0;
    if (errno == ECHILD) return -2;
    return -1;
}

/*
 * Safety net for the terminal.
 *
 * An agent asking for approval takes the terminal foreground so it can read
 * stdin. It hands it back on exit and on signals, but a SIGKILL leaves no
 * chance to clean up - and then the terminal belongs to a dead process group,
 * so the shell never regains it and the session looks frozen.
 *
 * The parent always outlives the agent, so it reclaims the terminal here. This
 * is a no-op in the normal case, where the agent already gave it back.
 */
static void reclaim_terminal(void) {
    if (!isatty(STDIN_FILENO)) return;

    pid_t mine = getpgrp();
    if (tcgetpgrp(STDIN_FILENO) == mine) return;   /* already ours */

    void (*old)(int) = signal(SIGTTOU, SIG_IGN);
    tcsetpgrp(STDIN_FILENO, mine);
    signal(SIGTTOU, old);
}

/*
 * When an exit status has been consumed by someone else, we cannot ask the
 * kernel how the agent ended - but the agent left evidence on disk. An AI agent
 * writes _output.txt only after producing a final response, so a non-empty file
 * means it got there. A worker leaves nothing, and for those we have no
 * evidence either way.
 *
 * This is a fallback for a case that should no longer happen now that the HTTP
 * server only reaps its own children. It exists because guessing "success" or
 * guessing "failure" are both wrong, and evidence beats either guess.
 */
static int agent_produced_output(const agent_t *agent) {
    char path[MAX_PATH_LEN + 16];
    snprintf(path, sizeof(path), "%s/_output.txt", agent->dir);

    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return st.st_size > 0;
}

/* Applies the "status was stolen" outcome: judge by evidence, and say plainly
   in the log that this is inference rather than a reported status. */
static int settle_unknown_status(agent_t *agent) {
    int produced = agent_produced_output(agent);

    if (agent->type == AGENT_TYPE_AI && produced) {
        LOG_W("agent_wait: '%s' was reaped elsewhere; it left a final output, "
              "treating it as finished", agent->id);
        agent->exit_code = 0;
        agent->status = AGENT_STOPPED;
    } else {
        LOG_W("agent_wait: '%s' was reaped elsewhere and left no output, "
              "treating it as failed", agent->id);
        agent->exit_code = -1;
        agent->status = AGENT_FAILED;
    }

    agent_forget(agent);
    reclaim_terminal();
    return agent->status == AGENT_STOPPED ? 0 : -1;
}

/*
 * Waits for the agent, polling every 100ms.
 *
 * It polls even when there is no timeout to enforce, which used to be a plain
 * blocking waitpid(). The poll is what makes a shutdown possible: the request
 * arrives as a flag, and a process parked in waitpid() cannot read a flag. The
 * cost is one wakeup per 100ms per running agent, which is nothing next to a
 * model call.
 */
int agent_wait(agent_t *agent) {
    if (agent->pid <= 0) return -1;

    long timeout = agent->limits.timeout_seconds;
    time_t deadline = timeout > 0 ? time(NULL) + timeout : 0;   /* 0 = no deadline */
    int status;

    for (;;) {
        int r = try_reap(agent->pid, &status);
        if (r == 1) {
            reclaim_terminal();
            int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            agent->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            agent->status = ok ? AGENT_STOPPED : AGENT_FAILED;
            LOG_I("agent_wait: '%s' finished, exit=%d status=%s",
                  agent->id, agent->exit_code,
                  ok ? "OK" : run_stopped(agent_outcome(agent)) ? "STOPPED" : "FAILED");
            agent_forget(agent);
            return ok ? 0 : -1;
        }
        if (r == -2) return settle_unknown_status(agent);   /* see try_reap */
        if (r < 0) {
            LOG_E("agent_wait: waitpid failed: %s", strerror(errno));
            agent->status = AGENT_FAILED;
            agent_forget(agent);
            reclaim_terminal();
            return -1;
        }

        /*
         * Shutdown. The sink has already sent SIGTERM to the group, so most
         * agents are on their way out and the reap above will catch them. This
         * branch is the escalation for one that is not: agent_stop waits out
         * its own grace period and then SIGKILLs the group, which is where a
         * stuck `make` or `docker build` under the agent actually dies.
         */
        if (shutdown_requested()) {
            LOG_W("agent_wait: shutdown requested, stopping '%s' (pid %d)",
                  agent->id, (int)agent->pid);
            agent_stop(agent);                   /* TERM, grace, KILL, reap */
            agent->status = AGENT_FAILED;
            reclaim_terminal();
            return -1;
        }

        if (deadline && time(NULL) >= deadline) {
            LOG_W("agent_wait: '%s' exceeded the %lds timeout, stopping it",
                  agent->id, timeout);
            agent_stop(agent);
            agent->status = AGENT_TIMEOUT;
            reclaim_terminal();
            return -1;
        }
        struct timespec ts = { 0, 100 * 1000 * 1000 }; /* 100ms */
        nanosleep(&ts, NULL);
    }
}

int agent_stop(agent_t *agent) {
    if (agent->pid <= 0) return 0;
    pid_t pid = agent->pid;

    LOG_I("agent_stop: controlled shutdown of '%s' (pid %d)", agent->id, (int)pid);

    /* 1. a polite request */
    signal_group(pid, SIGTERM);

    /* 2. grace period ~3s, checking whether it died */
    int status;
    for (int i = 0; i < 30; i++) {
        int r = try_reap(pid, &status);
        if (r == 1) { agent_forget(agent); LOG_I("agent_stop: '%s' stopped cleanly", agent->id); return 0; }
        if (r < 0)  { agent_forget(agent); return 0; }
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }

    /* 3. by force */
    LOG_W("agent_stop: '%s' did not respond to SIGTERM, sending SIGKILL", agent->id);
    signal_group(pid, SIGKILL);
    waitpid(pid, &status, 0); /* reap so no zombie remains */
    agent_forget(agent);
    return 0;
}

int agent_run_supervised(agent_t *agent, const char *task, int max_restarts) {
    agent->restart_count = 0;
    for (;;) {
        if (agent_start(agent, task) != 0) return -1;
        int rc = agent_wait(agent);
        if (rc == 0) return 0; /* success */

        /* Started again it would spend the same once more, up to the same limit. */
        if (run_stopped(agent_outcome(agent)) && agent->status != AGENT_TIMEOUT) return -1;

        /* Nor do we restart into a shutdown: the failure we just saw IS the
           shutdown, and restarting would fork an agent for the drain to kill. */
        if (shutdown_requested()) {
            LOG_W("supervised: '%s' not restarted, the server is shutting down",
                  agent->id);
            return -1;
        }

        /* We do not restart if it was stopped by timeout - it is probably structurally stuck. */
        if (agent->status == AGENT_TIMEOUT) {
            LOG_E("supervised: '%s' stopped by timeout, not restarting", agent->id);
            return -1;
        }
        if (agent->restart_count >= max_restarts) {
            LOG_E("supervised: '%s' failed, restart limit of %d reached",
                  agent->id, max_restarts);
            return -1;
        }
        agent->restart_count++;
        LOG_W("supervised: '%s' failed (exit=%d), restart %d/%d",
              agent->id, agent->exit_code, agent->restart_count, max_restarts);
    }
}
