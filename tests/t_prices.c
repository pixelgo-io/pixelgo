#include "test.h"
#include "usage.h"
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * What a model costs, and what happens when we do not know.
 *
 * A price for a whole family looks convenient and goes wrong quietly: Opus was
 * charged at the price of a model that had been retired, nearly four times too
 * much. So a built-in price belongs to one model, and one that is not in the
 * table costs 0 with a warning.
 */

#define M 1000000L

static long in_price(llm_provider_id_t p, const char *m)  { return usage_cost_micro(p, m, M, 0); }
static long out_price(llm_provider_id_t p, const char *m) { return usage_cost_micro(p, m, 0, M); }

static void test_known_models(void) {
    section("the current models have their own price");
    eq_int("sonnet 5.5 input",  in_price(LLM_PROVIDER_ANTHROPIC, "claude-sonnet-5-5"),  2000000);
    eq_int("sonnet 5.5 output", out_price(LLM_PROVIDER_ANTHROPIC, "claude-sonnet-5-5"), 10000000);
    eq_int("opus 5.6 input",    in_price(LLM_PROVIDER_ANTHROPIC, "claude-opus-5-6"),    4000000);
    eq_int("opus 5 is not opus 5.6", in_price(LLM_PROVIDER_ANTHROPIC, "claude-opus-5"), 5000000);
    eq_int("haiku 5.5 input",   in_price(LLM_PROVIDER_ANTHROPIC, "claude-haiku-5-5"),   100000);
    eq_int("gpt-4o-mini is not gpt-4o", in_price(LLM_PROVIDER_OPENAI, "gpt-4o-mini"),   150000);
}

static void test_names_with_a_date(void) {
    section("a dated name is the same model");
    eq_int("eight digits", in_price(LLM_PROVIDER_ANTHROPIC, "claude-haiku-4-5-20251001"), 1000000);
    eq_int("with dashes",  in_price(LLM_PROVIDER_OPENAI, "gpt-4o-2024-08-06"), 2500000);
    eq_int("latest",       in_price(LLM_PROVIDER_ANTHROPIC, "claude-opus-5-latest"), 5000000);
}

static void test_unknown_is_not_guessed(void) {
    section("another version is not given an old price");
    eq_int("a newer opus", in_price(LLM_PROVIDER_ANTHROPIC, "claude-opus-5-9"), 0);
    eq_int("a bigger variant", in_price(LLM_PROVIDER_OPENAI, "gpt-5.5-pro"), 0);
    eq_int("a gemini we never read about", in_price(LLM_PROVIDER_GEMINI, "gemini-9"), 0);
}

static void test_cached_input(void) {
    section("cached input is priced per model");
    eq_int("sonnet 5.5", usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-sonnet-5-5", 0, 0, 0, M), 100000);
    eq_int("sonnet 5",   usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-sonnet-5",   0, 0, 0, M), 200000);
    eq_int("fable 5.2",  usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-fable-5-2",  0, 0, 0, M), 200000);
    eq_int("writing to the cache costs a quarter more",
           usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-sonnet-5-5", 0, 0, M, 0), 2500000);
}

static void test_pricing_conf(void) {
    section("pricing.conf still overrides, by prefix");
    eq_int("the whole family is covered", in_price(LLM_PROVIDER_ANTHROPIC, "claude-opus-7-1"), 9000000);
    eq_int("the cached price is read",
           usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-opus-7-1", 0, 0, 0, M), 300000);
    eq_int("a line without one gets a tenth",
           usage_cost_micro_cached(LLM_PROVIDER_ANTHROPIC, "claude-test", 0, 0, 0, M), 400000);
    eq_int("a longer built-in name still wins", in_price(LLM_PROVIDER_ANTHROPIC, "claude-opus-5-6"), 4000000);
}

int main(int argc, char **argv) {
    /* The table is loaded once per process, so the overrides get their own. */
    if (argc > 1) {
        test_pricing_conf();
        return t_report("prices (pricing.conf)");
    }

    char self[4096], cmd[8400];
    if (!realpath(argv[0], self)) return 1;
    char dir[] = "/tmp/pixelgo_prices_XXXXXX";
    if (!mkdtemp(dir) || chdir(dir) != 0) return 1;   /* no pricing.conf here */

    test_known_models();
    test_names_with_a_date();
    test_unknown_is_not_guessed();
    test_cached_input();
    int failed = t_report("prices");
    fflush(stdout);

    FILE *f = fopen("pricing.conf", "w");
    if (!f) return 1;
    fprintf(f, "%s %s\n", "anthropic", "claude-opus 9.00 45.00 0.30");
    fprintf(f, "%s %s\n", "anthropic", "claude-test 4.00 20.00");
    fclose(f);
    snprintf(cmd, sizeof(cmd), "'%s' conf", self);
    if (system(cmd) != 0) failed = 1;

    unlink("pricing.conf");
    if (chdir("/") == 0) rmdir(dir);
    return failed;
}
