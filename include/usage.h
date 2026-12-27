#ifndef USAGE_H
#define USAGE_H

#include "agent.h"

/*
 * Tracking token usage and cost.
 *
 * WHY it matters: the project's central argument is that you can put the cheap
 * model (Gemini Flash) to do the volume work and the expensive model (Claude/GPT)
 * only where reasoning is really needed. But without NUMBERS, it is just a claim.
 * With numbers, it is a demonstration: "this graph cost $0.04 instead of $0.31".
 *
 * Each provider reports usage differently:
 *   Anthropic: usage.input_tokens / usage.output_tokens
 *   OpenAI:    usage.prompt_tokens / usage.completion_tokens
 *   Gemini:    usageMetadata.promptTokenCount / candidatesTokenCount
 * The adapters normalize them into the structure below, so the rest of the code
 * does not know the difference.
 */

typedef struct {
    long input_tokens;
    long output_tokens;
    /*
     * Prompt-cache tokens (Anthropic only for now; other adapters leave these
     * at 0, which is always correct for them - no special-casing needed
     * elsewhere). These are NOT included in input_tokens: Anthropic reports
     * them as separate counters, and they are priced differently (writing a
     * cache entry costs more than a plain input token, reading one costs
     * much less), so folding them into input_tokens would silently misprice
     * every cached request.
     */
    long cache_write_tokens;     /* tokens written into a new cache entry   */
    long cache_read_tokens;      /* tokens served from an existing entry    */
    /* The cost in micro-dollars (1 USD = 1,000,000). We use integers to avoid
       floating-point rounding errors when summing. */
    long cost_micro_usd;
} usage_t;

/* Is there a price for this model? Without one its cost is reported as 0. */
int usage_price_known(llm_provider_id_t provider, const char *model);

/*
 * Reads pricing.conf, once per process. To be called before a process moves into
 * a workspace: from there the file is not found, or the one found is one that an
 * agent wrote, with the prices it likes.
 */
void usage_load_prices(void);

/* Adds the usage of `add` to `total`. */
void usage_add(usage_t *total, const usage_t *add);

/*
 * Computes the cost for a given model, in micro-dollars.
 * Prices are per 1 MILLION tokens (as the providers publish them).
 * If the model is not in the table, returns 0 and logs a warning - we do not
 * invent a price, so we do not display false numbers.
 */
long usage_cost_micro(llm_provider_id_t provider, const char *model,
                      long input_tokens, long output_tokens);

/*
 * Same as usage_cost_micro, but also prices the two cache counters:
 *   cache_write_tokens - charged at CACHE_WRITE_MULTIPLIER x the model's
 *                        normal input price (Anthropic: ~1.25x, 5-minute TTL)
 *   cache_read_tokens  - charged at the model's own price for cached input,
 *                        which is a column of the pricing table
 */
long usage_cost_micro_cached(llm_provider_id_t provider, const char *model,
                             long input_tokens, long output_tokens,
                             long cache_write_tokens, long cache_read_tokens);

/* Formats the cost for display: "$0.0342", or "$1.25" from one dollar up.
   out must be >= 16 bytes. */
void usage_format_cost(long cost_micro_usd, char *out, size_t out_size);

/*
 * What would the SAME usage have cost if everything had run on model `model`?
 * This is the number that demonstrates the savings: you compare the graph's real
 * cost (mixed models) with the hypothetical cost on a single expensive model.
 */
long usage_cost_if_all_on(llm_provider_id_t provider, const char *model,
                          long input_tokens, long output_tokens);

/*
 * Reads an agent's usage from <agent_dir>/_usage.json. Returns 1 if the file
 * existed and parsed, 0 otherwise - a missing file is the normal case for an
 * agent that has not run yet, not an error.
 *
 * WHY it lives here and takes a directory rather than an agent_t: two callers
 * need it, and they do not hold the same thing. The orchestrator has agents;
 * the API route has a workspace it loaded for one request. A second copy of
 * this parser would drift from the first the next time a field is added to
 * _usage.json, and the symptom would be a cost report and a route disagreeing
 * about the bill.
 *
 * The file covers the agent's last run. In a graph that is every visit made to
 * it in that run, added up; `visits` says how many. A one-shot is one visit.
 *
 * `model`, `provider` and `visits` are optional: pass NULL for any of them.
 */
int usage_read_dir(const char *agent_dir, usage_t *out,
                   char *model, size_t model_size,
                   llm_provider_id_t *provider, int *visits);

/*
 * Records one visit in <agent_dir>/_usage.json. When `run_id` is not empty and
 * the file belongs to the same run, the visit is added to what is there;
 * otherwise the file starts again. Returns 1 on success.
 */
int usage_write_visit(const char *agent_dir, const char *agent_id, const char *run_id,
                      llm_provider_id_t provider, const char *model,
                      const usage_t *visit);

/* Forgets an agent's usage, so a node the next run never reaches adds nothing. */
void usage_clear_dir(const char *agent_dir);

/* The name of the pricing table used (for transparency - prices change). */
const char *usage_pricing_note(void);

#endif
