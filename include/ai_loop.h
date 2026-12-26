#ifndef AI_LOOP_H
#define AI_LOOP_H

#include "agent.h"
#include <stddef.h>

/*
 * Maximum number of iterations (assistant turn -> tool -> assistant ...) before
 * we stop the loop, so it does not run forever if the model gets stuck
 * requesting tools without finishing.
 *
 * 20 is enough for editing code, and far too few for anything involving
 * containers: bringing up a Docker stack costs several turns just to inspect
 * the environment before the first file is written, and every failed build
 * costs two more. Hitting the ceiling looks exactly like a crash from the
 * outside - the agent stops with no final response and the graph reports a
 * failed node - so the limit is worth raising and worth being able to change
 * without a rebuild.
 *
 * Override with PIXELGO_MAX_ITERATIONS.
 */
#define AI_LOOP_MAX_ITERATIONS 40

/* Reads the effective limit, honouring PIXELGO_MAX_ITERATIONS. */
int ai_loop_max_iterations(void);

/*
 * The limit that applies to THIS agent: its own value if it has one, the
 * global otherwise.
 *
 * `from_agent`, when not NULL, is set to 1 if the agent's own setting won and
 * 0 if it inherited. The caller needs that to log advice that is actually
 * true - telling somebody to raise PIXELGO_MAX_ITERATIONS is wrong for an
 * agent that has a number of its own.
 */
int ai_loop_max_iterations_for(const agent_t *agent, int *from_agent);

/*
 * Runs the full loop of an AI agent for a given task/message.
 *
 * persist_history:
 *   0 = isolated conversation (one-shot). The history is NOT saved and NOT
 *       loaded. This is `agent run`: one question, one answer, no trace.
 *   1 = continuous conversation. The history is loaded at the start and saved
 *       at the end, so the model remembers the previous turns.
 *
 * WHICH FILE that history is, when persist_history is 1, depends on the
 * agent's run_id (see agent.h):
 *   - no run_id  -> _history.json, the agent's own ongoing chat with a person.
 *   - a run_id   -> _history-<run_id>.json, scoped to one graph run, so a node
 *                   reached twice in that run continues instead of starting
 *                   over, and two runs of the same graph do not see each other.
 *
 * Nodes in a graph therefore run with persist_history=1 and a run_id. They used
 * to run with 0, which is why a review loop's reviewer had forgotten its own
 * objection by the time the coder answered it.
 *
 * Returns 0 on success, -1 on error.
 */
int ai_loop_run_ex(agent_t *agent, const char *task, int persist_history);

/*
 * Like ai_loop_run_ex, but also returns the final response in `out` (if out != NULL).
 * Needed for the web API: there we cannot read from stdout, we need the text in
 * order to send it in the HTTP response.
 * out_size: the buffer size. The response is always NUL-terminated.
 * When the run fails because the iteration limit was reached, out says so. For
 * any other failure it is empty and the reason is in the log.
 */
int ai_loop_run_capture(agent_t *agent, const char *task, int persist_history,
                        char *out, size_t out_size);

/* The classic variant (one-shot, without persistent history). Kept for existing
   callers (orchestrator, agent_run). Equivalent to ai_loop_run_ex(a, t, 0). */
int ai_loop_run(agent_t *agent, const char *task);

#endif
