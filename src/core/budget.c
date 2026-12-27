#include "budget.h"
#include "log.h"
#include "provider.h"
#include "usage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>

#define BUDGET_MAX 1000000000000L   /* a million dollars; also keeps the sums small */

typedef struct {
    long limit;
    long spent;    /* only through __atomic: several agents write it */
} run_budget_t;

static run_budget_t *g_run = NULL;

int budget_parse(const char *text, long *out) {
    if (!text || !out) return 0;
    while (*text == ' ') text++;
    if (strcasecmp(text, "off") == 0) { *out = BUDGET_OFF; return 1; }

    int dollar_sign = *text == '$';
    if (dollar_sign) text++;

    /* Digits by hand: strtod takes "inf", "1e9" and the locale's decimal mark. */
    long whole = 0, fraction = 0, unit = 100000;
    int digits = 0, decimals = 0;
    for (; *text >= '0' && *text <= '9'; text++, digits++) {
        whole = whole * 10 + (*text - '0');
        if (whole > BUDGET_MAX) return 0;
    }
    if (*text == '.' || *text == ',') {
        char mark = *text++;
        for (; *text >= '0' && *text <= '9'; text++, digits++, decimals++) {
            if (decimals == 6) return 0;
            fraction += (*text - '0') * unit;
            unit /= 10;
        }
        /* "1,000" is a thousand to some and one to others. */
        if (!decimals || (mark == ',' && decimals == 3)) return 0;
    }
    if (!digits) return 0;

    long value;
    if (strcmp(text, "") == 0) {
        if (whole > BUDGET_MAX / 1000000) return 0;
        value = whole * 1000000 + fraction;
    } else if (!dollar_sign && strcmp(text, "c") == 0) {
        if (whole > BUDGET_MAX / 10000) return 0;
        value = whole * 10000 + fraction / 100;
    } else if (!dollar_sign && strcmp(text, "u") == 0 && !decimals) {
        value = whole;
    } else {
        return 0;
    }
    if (value == 0 && (whole || fraction)) return 0;   /* too small to count */
    *out = value ? value : BUDGET_OFF;
    return 1;
}

void budget_format(long micro_usd, char *out, size_t out_size) {
    if (micro_usd > 0 && micro_usd < 100)
        snprintf(out, out_size, "$%.6f", (double)micro_usd / 1000000.0);
    else
        usage_format_cost(micro_usd, out, out_size);
}

static long resolve(long own, const char *name) {
    if (own != BUDGET_UNSET) return own;
    const char *env = getenv(name);
    if (!env || !env[0]) return BUDGET_OFF;

    long v;
    if (budget_parse(env, &v)) return v;
    LOG_E("%s='%s' is not an amount (expected e.g. $5, 0.50, 50c or off)", name, env);
    return BUDGET_BAD;
}

long budget_for_agent(const agent_t *agent) {
    return resolve(agent->cfg.ai.budget_micro_usd, "PIXELGO_BUDGET");
}

long budget_for_run(long own) {
    return resolve(own, "PIXELGO_RUN_BUDGET");
}

int budget_run_begin(long limit) {
    budget_run_end();
    if (limit == BUDGET_BAD) return 0;
    if (limit <= 0) return 1;

    void *p = mmap(NULL, sizeof(*g_run), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { LOG_E("budget: no memory for the run's budget"); return 0; }
    g_run = p;
    g_run->limit = limit;

    char text[32];
    budget_format(limit, text, sizeof(text));
    LOG_I("budget: this run may spend %s", text);
    return 1;
}

void budget_run_add(long micro_usd) {
    if (g_run) __atomic_add_fetch(&g_run->spent, micro_usd, __ATOMIC_SEQ_CST);
}

void budget_run_end(void) {
    if (g_run) munmap(g_run, sizeof(*g_run));
    g_run = NULL;
}

int budget_check(const agent_t *agent, long spent, char *why, size_t why_size) {
    long own = budget_for_agent(agent);
    if (own == BUDGET_BAD) {
        snprintf(why, why_size, "the budget of this agent is not an amount "
                 "(check its budget in workspace.conf, or PIXELGO_BUDGET)");
        return -1;
    }
    if (own <= 0 && !g_run) return 0;

    if (!usage_price_known(agent->cfg.ai.provider, agent->cfg.ai.model)) {
        snprintf(why, why_size, "there is a budget, but no price is known for %.100s, "
                 "so it would count as free. Add it to pricing.conf",
                 agent->cfg.ai.model);
        return -1;
    }

    char a[32], b[32];
    if (own > 0 && spent >= own) {
        budget_format(own, a, sizeof(a));
        budget_format(spent, b, sizeof(b));
        snprintf(why, why_size, "stopped by the budget of this agent: %s, spent %s", a, b);
        return 1;
    }
    if (g_run) {
        long all = __atomic_load_n(&g_run->spent, __ATOMIC_SEQ_CST);
        if (all >= g_run->limit) {
            budget_format(g_run->limit, a, sizeof(a));
            budget_format(all, b, sizeof(b));
            snprintf(why, why_size, "stopped by the budget of the run: %s, spent %s", a, b);
            return 1;
        }
    }
    return 0;
}
