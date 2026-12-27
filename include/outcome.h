#ifndef OUTCOME_H
#define OUTCOME_H

/*
 * How a run ended, of one agent or of a whole graph. ai_loop_run*() and
 * orchestrator_run() return it, and an agent's process says it with its exit
 * code.
 *
 * "Stopped" and "failed" are different answers. A run that was stopped did what
 * it was told: somebody set a limit and it was reached. A failed one broke.
 */
#define RUN_OK                    0
#define RUN_FAILED               (-1)
#define RUN_STOPPED_BY_BUDGET    (-2)
#define RUN_STOPPED_BY_ITERATIONS (-3)
#define RUN_STOPPED_BY_STEPS     (-4)   /* a graph: ORCH_MAX_STEPS */
#define RUN_STOPPED_BY_TIME      (-5)   /* limit_timeout_seconds   */
#define RUN_STOPPED_BY_SHUTDOWN  (-6)   /* the server was stopped  */
#define RUN_CUT                  (-7)   /* failed: an answer that was cut short */

/* Was it stopped, rather than finished or failed? */
int run_stopped(int outcome);

/* One word for it, for programs: "" for RUN_OK, "error" for RUN_FAILED, then
   "budget", "iterations", "steps", "time", "shutdown", "output_limit". */
const char *run_reason(int outcome);

/* To an exit code and back. Any other code is a failure. */
int run_exit_code(int outcome);
int run_from_exit_code(int code);

#endif
