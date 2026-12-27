#ifndef BUDGET_H
#define BUDGET_H

#include "agent.h"
#include <stddef.h>

/*
 * How much money a run may spend, in micro-dollars (1 USD = 1,000,000).
 *
 * There are two, because one does not replace the other. An agent's own budget
 * covers one run of that agent; a loop that keeps coming back to it starts it
 * again each time. The run's budget covers a whole graph, all visits together.
 *
 * Both are looked at before each request to a model, so what is spent beyond a
 * budget is at most the request that crossed it - one for each agent that was
 * running at that moment.
 *
 * It counts what the providers reported and the price table knows. It is not an
 * estimate, and not a substitute for a limit set at the provider.
 */

#define BUDGET_UNSET  0L    /* not given: the environment decides            */
#define BUDGET_OFF  (-1L)   /* "off": no limit, whatever the environment says */
#define BUDGET_BAD  (-2L)   /* given, but unreadable: nothing may be spent    */

/* What ai_loop_run*() and orchestrator_run() return for a run that a budget
   stopped, and what such an agent's process exits with. */
#define RUN_STOPPED_BY_BUDGET (-2)
#define BUDGET_EXIT_CODE      3

/*
 * Reads an amount the way a person writes it: "$5", "5", "0.50", "0,50", "50c".
 * A plain number is dollars; micro-dollars need a "u" ("500000u"), because 5
 * must not mean two things. "off" and "0" give BUDGET_OFF.
 * Returns 1, or 0 when it is none of these.
 */
int budget_parse(const char *text, long *out);

/* "$0.0123"; below a hundredth of a cent, all six decimals. */
void budget_format(long micro_usd, char *out, size_t out_size);

/* The budget in effect: `own` if it was given, otherwise the environment's -
   PIXELGO_BUDGET for one agent, PIXELGO_RUN_BUDGET for a graph. The result is an
   amount, BUDGET_OFF or BUDGET_BAD. */
long budget_for_agent(const agent_t *agent);
long budget_for_run(long own);

/*
 * Starts counting what a graph run spends. The count is shared with every
 * process forked after this, so agents running at the same time see each
 * other's spending. `limit` is what budget_for_run() returned; without a limit
 * nothing is counted. Returns 0 if the budget cannot be kept.
 */
int  budget_run_begin(long limit);
void budget_run_add(long micro_usd);
void budget_run_end(void);

/*
 * May this agent send another request, having spent `spent` so far?
 *    0  yes
 *    1  no, a budget was reached
 *   -1  no, there is a budget and it cannot be kept: it is unreadable, or no
 *       price is known for the model, which would count as free
 * `why` receives the reason.
 */
int budget_check(const agent_t *agent, long spent, char *why, size_t why_size);

#endif
