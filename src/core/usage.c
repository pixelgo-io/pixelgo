#include "usage.h"
#include "provider.h"
#include "json_util.h"
#include "cJSON.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * THE PRICING TABLE.
 *
 * CAREFUL: model prices CHANGE often. The values here are a reasonable starting
 * point, but they are NOT guaranteed to be current. Check them on the providers'
 * pricing pages.
 *
 * You can override any price from a config file (pricing.conf), without
 * recompiling - see load_pricing_overrides(). This way you are not stuck with old
 * hardcoded prices.
 *
 * The prices are in MICRO-DOLLARS PER MILLION TOKENS.
 *   E.g. $3.00 / 1M tokens  ->  3000000 micro-USD / 1M tokens
 *
 * Model matching is done on PREFIX, so we also catch the dated variants
 * ("claude-sonnet-4-5-20250929" matches "claude-sonnet-4-5").
 */

typedef struct {
    llm_provider_id_t provider;
    char model_prefix[64];
    long input_per_mtok;    /* micro-USD per 1M input tokens   */
    long output_per_mtok;   /* micro-USD per 1M output tokens  */
} price_t;

#define MAX_PRICES 64

static price_t g_prices[MAX_PRICES] = {
    /* --- Anthropic --- */
    { LLM_PROVIDER_ANTHROPIC, "claude-opus",    15000000, 75000000 },
    { LLM_PROVIDER_ANTHROPIC, "claude-sonnet",   3000000, 15000000 },
    { LLM_PROVIDER_ANTHROPIC, "claude-haiku",    1000000,  5000000 },

    /* --- OpenAI --- */
    { LLM_PROVIDER_OPENAI,    "gpt-4o-mini",      150000,   600000 },
    { LLM_PROVIDER_OPENAI,    "gpt-4o",          2500000, 10000000 },
    { LLM_PROVIDER_OPENAI,    "gpt-4",          30000000, 60000000 },

    /* --- Gemini --- */
    { LLM_PROVIDER_GEMINI,    "gemini-2.0-flash", 100000,   400000 },
    { LLM_PROVIDER_GEMINI,    "gemini-1.5-flash",  75000,   300000 },
    { LLM_PROVIDER_GEMINI,    "gemini-1.5-pro",  1250000,  5000000 },
    { LLM_PROVIDER_GEMINI,    "gemini",           100000,   400000 },  /* fallback */
};
static int g_price_count = 10;
static int g_pricing_loaded = 0;

/*
 * Loads price overrides from pricing.conf, if it exists.
 * Format (one line per model):
 *   provider model_prefix input_per_mtok_usd output_per_mtok_usd
 * Example:
 *   anthropic claude-sonnet 3.00 15.00
 *   gemini gemini-2.0-flash 0.10 0.40
 *
 * This way you can update the prices without recompiling - important, because
 * they change.
 */
static void load_pricing_overrides(void) {
    if (g_pricing_loaded) return;
    g_pricing_loaded = 1;

    FILE *f = fopen("pricing.conf", "r");
    if (!f) return;

    char line[256];
    int loaded = 0;

    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') continue;

        char prov[32], model[64];
        double in_usd, out_usd;
        if (sscanf(line, "%31s %63s %lf %lf", prov, model, &in_usd, &out_usd) != 4)
            continue;

        llm_provider_id_t pid = provider_from_string(prov);
        if (pid == LLM_PROVIDER_UNKNOWN) continue;

        /* we overwrite if it exists, otherwise we add */
        int found = -1;
        for (int i = 0; i < g_price_count; i++)
            if (g_prices[i].provider == pid &&
                strcmp(g_prices[i].model_prefix, model) == 0) { found = i; break; }

        int idx = (found >= 0) ? found : g_price_count;
        if (idx >= MAX_PRICES) break;

        g_prices[idx].provider = pid;
        snprintf(g_prices[idx].model_prefix, sizeof(g_prices[idx].model_prefix), "%s", model);
        g_prices[idx].input_per_mtok  = (long)(in_usd * 1000000.0);
        g_prices[idx].output_per_mtok = (long)(out_usd * 1000000.0);

        if (found < 0) g_price_count++;
        loaded++;
    }
    fclose(f);

    if (loaded > 0)
        LOG_I("usage: loaded %d prices from pricing.conf", loaded);
}

/* Looks up the price for a model. Prefix matching (the LONGEST prefix wins, so
   "gpt-4o-mini" is not caught by "gpt-4o"). */
static const price_t *find_price(llm_provider_id_t provider, const char *model) {
    load_pricing_overrides();

    const price_t *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < g_price_count; i++) {
        if (g_prices[i].provider != provider) continue;

        size_t plen = strlen(g_prices[i].model_prefix);
        if (strncmp(model, g_prices[i].model_prefix, plen) != 0) continue;

        if (plen > best_len) {
            best = &g_prices[i];
            best_len = plen;
        }
    }
    return best;
}

long usage_cost_micro(llm_provider_id_t provider, const char *model,
                      long input_tokens, long output_tokens) {
    if (!model || !model[0]) return 0;

    const price_t *p = find_price(provider, model);
    if (!p) {
        /* We do NOT invent a price - better 0 than a false number. */
        LOG_W("usage: I do not know the price for '%s' (%s). Add it to pricing.conf.",
              model, provider_to_string(provider));
        return 0;
    }

    /* cost = tokens * price_per_million / 1,000,000 */
    long cost = 0;
    cost += (input_tokens  * p->input_per_mtok)  / 1000000;
    cost += (output_tokens * p->output_per_mtok) / 1000000;
    return cost;
}

long usage_cost_if_all_on(llm_provider_id_t provider, const char *model,
                          long input_tokens, long output_tokens) {
    return usage_cost_micro(provider, model, input_tokens, output_tokens);
}

/*
 * Fixed by Anthropic's cache pricing (5-minute, "ephemeral" TTL - the only kind
 * this project writes), not by the model: a write costs 25% more than a plain
 * input token, a read costs 90% less. If a longer-lived (1-hour) cache is ever
 * added, this is the one place that needs a second multiplier.
 */
#define CACHE_WRITE_MULTIPLIER 1.25
#define CACHE_READ_MULTIPLIER  0.10

long usage_cost_micro_cached(llm_provider_id_t provider, const char *model,
                             long input_tokens, long output_tokens,
                             long cache_write_tokens, long cache_read_tokens) {
    if (!model || !model[0]) return 0;

    const price_t *p = find_price(provider, model);
    if (!p) {
        LOG_W("usage: I do not know the price for '%s' (%s). Add it to pricing.conf.",
              model, provider_to_string(provider));
        return 0;
    }

    long cost = 0;
    cost += (input_tokens  * p->input_per_mtok)  / 1000000;
    cost += (output_tokens * p->output_per_mtok) / 1000000;
    cost += (long)((double)cache_write_tokens * p->input_per_mtok * CACHE_WRITE_MULTIPLIER) / 1000000;
    cost += (long)((double)cache_read_tokens  * p->input_per_mtok * CACHE_READ_MULTIPLIER)  / 1000000;
    return cost;
}

void usage_add(usage_t *total, const usage_t *add) {
    if (!total || !add) return;
    total->input_tokens       += add->input_tokens;
    total->output_tokens      += add->output_tokens;
    total->cache_write_tokens += add->cache_write_tokens;
    total->cache_read_tokens  += add->cache_read_tokens;
    total->cost_micro_usd     += add->cost_micro_usd;
}

void usage_format_cost(long cost_micro_usd, char *out, size_t out_size) {
    if (!out || out_size == 0) return;

    /* Below a dollar, four decimals: most runs cost cents, and with two decimals
       the total does not look like the sum of its parts. */
    double usd = (double)cost_micro_usd / 1000000.0;
    if (cost_micro_usd > 0 && cost_micro_usd < 1000000)
        snprintf(out, out_size, "$%.4f", usd);
    else
        snprintf(out, out_size, "$%.2f", usd);
}

const char *usage_pricing_note(void) {
    load_pricing_overrides();
    static char note[128];
    snprintf(note, sizeof(note),
             "%d prices loaded%s (prices change - check pricing.conf)",
             g_price_count,
             g_pricing_loaded ? "" : "");
    return note;
}

/*
 * Reading <agent_dir>/_usage.json. See usage.h for why this is here and not in
 * the orchestrator, where it used to live.
 */
int usage_read_dir(const char *agent_dir, usage_t *out,
                   char *model, size_t model_size,
                   llm_provider_id_t *provider, int *visits) {
    if (!agent_dir || !out) return 0;

    char path[1024];
    if (snprintf(path, sizeof(path), "%s/_usage.json", agent_dir) >= (int)sizeof(path))
        return 0;

    FILE *f = fopen(path, "r");
    if (!f) return 0;

    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);

    cJSON *o = cJSON_Parse(buf);
    if (!o) return 0;

    cJSON *in   = cJSON_GetObjectItemCaseSensitive(o, "input_tokens");
    cJSON *out_ = cJSON_GetObjectItemCaseSensitive(o, "output_tokens");
    cJSON *cw   = cJSON_GetObjectItemCaseSensitive(o, "cache_write_tokens");
    cJSON *cr   = cJSON_GetObjectItemCaseSensitive(o, "cache_read_tokens");
    cJSON *cost = cJSON_GetObjectItemCaseSensitive(o, "cost_micro_usd");

    out->input_tokens       = cJSON_IsNumber(in)   ? (long)in->valuedouble   : 0;
    out->output_tokens      = cJSON_IsNumber(out_) ? (long)out_->valuedouble : 0;
    out->cache_write_tokens = cJSON_IsNumber(cw)   ? (long)cw->valuedouble   : 0;
    out->cache_read_tokens  = cJSON_IsNumber(cr)   ? (long)cr->valuedouble   : 0;
    out->cost_micro_usd     = cJSON_IsNumber(cost) ? (long)cost->valuedouble : 0;

    if (model && model_size) json_get_string(o, "model", model, model_size);
    if (provider) {
        char p[32];
        if (json_get_string(o, "provider", p, sizeof(p)))
            *provider = provider_from_string(p);
    }
    if (visits) {
        cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "visits");
        *visits = cJSON_IsNumber(v) ? v->valueint : 1;
    }
    cJSON_Delete(o);
    return 1;
}

static int usage_path(const char *agent_dir, char *out, size_t out_size) {
    return agent_dir &&
           snprintf(out, out_size, "%s/_usage.json", agent_dir) < (int)out_size;
}

/* Does the usage on disk belong to the run `run_id`? */
static int usage_is_from_run(const char *path, const char *run_id) {
    if (!run_id || !run_id[0]) return 0;

    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);

    cJSON *o = cJSON_Parse(buf);
    if (!o) return 0;
    char run[64] = "";
    json_get_string(o, "run", run, sizeof(run));
    cJSON_Delete(o);
    return strcmp(run, run_id) == 0;
}

int usage_write_visit(const char *agent_dir, const char *agent_id, const char *run_id,
                      llm_provider_id_t provider, const char *model,
                      const usage_t *visit) {
    char path[1024];
    if (!visit || !usage_path(agent_dir, path, sizeof(path))) return 0;

    usage_t sum = {0};
    int visits = 0;
    if (usage_is_from_run(path, run_id))
        usage_read_dir(agent_dir, &sum, NULL, 0, NULL, &visits);
    usage_add(&sum, visit);
    visits++;

    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fprintf(f,
        "{\"agent\":\"%s\",\"provider\":\"%s\",\"model\":\"%s\","
        "\"run\":\"%s\",\"visits\":%d,"
        "\"input_tokens\":%ld,\"output_tokens\":%ld,"
        "\"cache_write_tokens\":%ld,\"cache_read_tokens\":%ld,"
        "\"cost_micro_usd\":%ld}\n",
        agent_id, provider_to_string(provider), model,
        run_id ? run_id : "", visits,
        sum.input_tokens, sum.output_tokens,
        sum.cache_write_tokens, sum.cache_read_tokens, sum.cost_micro_usd);
    return fclose(f) == 0;
}

void usage_clear_dir(const char *agent_dir) {
    char path[1024];
    if (usage_path(agent_dir, path, sizeof(path))) remove(path);
}
