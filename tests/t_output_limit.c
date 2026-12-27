#include "test.h"
#include "cJSON.h"
#include "flow.h"
#include "jobs.h"
#include "orchestrator.h"
#include "provider.h"
#include "provider_internal.h"
#include "workspace.h"
#include <curl/curl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * An answer that was stopped by a limit is not an answer.
 *
 * Every API says when it stopped a model before it finished. pixelgo ignored
 * it: half an article went to the next agent as if it were whole, half a tool
 * call was run, and the graph ended as a success.
 *
 * The network is replaced here, so that the request can be looked at and the
 * response chosen; all the rest is the real code.
 */

static char g_sent[65536];              /* the body of the last request */
static const char *g_reply;             /* what the provider answers    */
static size_t (*g_write)(void *, size_t, size_t, void *);
static void *g_write_data;

#undef curl_easy_setopt
#undef curl_easy_getinfo
CURLcode curl_easy_setopt(CURL *c, CURLoption o, ...) {
    (void)c;
    va_list ap;
    va_start(ap, o);
    if (o == CURLOPT_POSTFIELDS)
        snprintf(g_sent, sizeof(g_sent), "%s", va_arg(ap, const char *));
    else if (o == CURLOPT_WRITEFUNCTION)
        g_write = va_arg(ap, size_t (*)(void *, size_t, size_t, void *));
    else if (o == CURLOPT_WRITEDATA)
        g_write_data = va_arg(ap, void *);
    va_end(ap);
    return CURLE_OK;
}
CURLcode curl_easy_perform(CURL *c) {
    (void)c;
    char reply[4096];
    snprintf(reply, sizeof(reply), "%s", g_reply);
    g_write(reply, 1, strlen(reply), g_write_data);
    return CURLE_OK;
}
CURLcode curl_easy_getinfo(CURL *c, CURLINFO i, ...) {
    (void)c;
    va_list ap;
    va_start(ap, i);
    if (i == CURLINFO_RESPONSE_CODE) *va_arg(ap, long *) = 200;
    va_end(ap);
    return CURLE_OK;
}

#define CLAUDE(content, stop) "{\"content\":[" content "],\"stop_reason\":\"" stop "\"," \
    "\"usage\":{\"input_tokens\":100,\"output_tokens\":300}}"
#define TEXT "{\"type\":\"text\",\"text\":\"Once upon a\"}"
#define CALL "{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"write_file\"," \
             "\"input\":{\"path\":\"x.txt\",\"content\":\"half\"}}"

static agent_t agent_of(const char *id, llm_provider_id_t p) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.type = AGENT_TYPE_AI;
    a.cfg.ai.provider = p;
    snprintf(a.cfg.ai.model, sizeof(a.cfg.ai.model), "%s",
             p == LLM_PROVIDER_ANTHROPIC ? "claude-haiku-5-5" : "some-model");
    return a;
}

/* One call; the caller frees the response. */
static int call(llm_provider_id_t p, const char *reply, provider_response_t *r) {
    agent_t a = agent_of("a", p);
    cJSON *messages = cJSON_Parse("[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}]");
    cJSON *tools = cJSON_CreateArray();
    g_reply = reply;
    int rc = provider_call(&a, messages, tools, r);
    cJSON_Delete(messages);
    cJSON_Delete(tools);
    return rc;
}

static void is_cut(const char *what, llm_provider_id_t p, const char *reply, const char *says) {
    provider_response_t r;
    int rc = call(p, reply, &r);
    ok(what, rc == 0 && strcmp(r.stop_reason, "cut") == 0);
    ok("  it says which limit", strstr(r.error, says) != NULL);
    eq_int("  and the tokens are counted", r.usage.output_tokens, 300);
    provider_response_free(&r);
}

static void is_whole(const char *what, llm_provider_id_t p, const char *reply, const char *stop) {
    provider_response_t r;
    int rc = call(p, reply, &r);
    ok(what, rc == 0 && strcmp(r.stop_reason, stop) == 0);
    provider_response_free(&r);
}

static void test_the_setting(void) {
    section("the limit");
    int chosen = 1;
    unsetenv("PIXELGO_MAX_OUTPUT_TOKENS");
    eq_int("without a setting", provider_max_output_tokens(&chosen), 20000);
    eq_int("nobody chose it", chosen, 0);
    eq_int("ten minutes are allowed for it", provider_timeout_sec(), 600);
    setenv("PIXELGO_MAX_OUTPUT_TOKENS", "300", 1);
    eq_int("with one", provider_max_output_tokens(&chosen), 300);
    eq_int("somebody did", chosen, 1);
    setenv("PIXELGO_MAX_OUTPUT_TOKENS", "40000", 1);
    eq_int("a higher one gets more time", provider_timeout_sec(), 1200);
    setenv("PIXELGO_MAX_OUTPUT_TOKENS", "9999999", 1);
    eq_int("there is a ceiling", provider_max_output_tokens(NULL), 64000);
    const char *bad[] = { "0", "-5", "many", "30k" };
    for (int i = 0; i < 4; i++) {
        setenv("PIXELGO_MAX_OUTPUT_TOKENS", bad[i], 1);
        eq_int(bad[i], provider_max_output_tokens(&chosen), 20000);
    }
    unsetenv("PIXELGO_MAX_OUTPUT_TOKENS");
}

static void test_each_provider(void) {
    section("Claude");
    is_cut("a text that was cut", LLM_PROVIDER_ANTHROPIC, CLAUDE(TEXT, "max_tokens"), "20000 output tokens");
    ok("  the limit is in the request", strstr(g_sent, "\"max_tokens\":20000") != NULL);
    is_cut("a tool call that was cut", LLM_PROVIDER_ANTHROPIC, CLAUDE(CALL, "max_tokens"), "20000");
    is_cut("cut while still thinking", LLM_PROVIDER_ANTHROPIC, CLAUDE("", "max_tokens"), "20000");
    is_cut("a full context window", LLM_PROVIDER_ANTHROPIC,
           CLAUDE(TEXT, "model_context_window_exceeded"), "its own length limit");
    is_whole("a finished answer", LLM_PROVIDER_ANTHROPIC, CLAUDE(TEXT, "end_turn"), "end_turn");
    is_whole("a whole tool call", LLM_PROVIDER_ANTHROPIC, CLAUDE(CALL, "tool_use"), "tool_use");

    section("OpenAI");
#define OPENAI(message, stop) "{\"choices\":[{\"message\":{" message "},\"finish_reason\":\"" stop "\"}]," \
    "\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":300}}"
#define O_CALL "\"tool_calls\":[{\"id\":\"t\",\"function\":{\"name\":\"write_file\",\"arguments\":\"{\\\"pa\"}}]"
    is_cut("a text that was cut", LLM_PROVIDER_OPENAI, OPENAI("\"content\":\"Once\"", "length"), "its own length limit");
    ok("  no limit of ours is in the request", strstr(g_sent, "max_completion_tokens") == NULL);
    is_cut("a tool call that was cut", LLM_PROVIDER_OPENAI, OPENAI(O_CALL, "length"), "its own");
    is_whole("a finished answer", LLM_PROVIDER_OPENAI, OPENAI("\"content\":\"Once\"", "stop"), "end_turn");

    section("Gemini");
#define GEMINI(content, stop) "{\"candidates\":[{" content "\"finishReason\":\"" stop "\"}]," \
    "\"usageMetadata\":{\"promptTokenCount\":100,\"candidatesTokenCount\":300}}"
    is_cut("a text that was cut", LLM_PROVIDER_GEMINI,
           GEMINI("\"content\":{\"parts\":[{\"text\":\"Once\"}]},", "MAX_TOKENS"), "its own length limit");
    ok("  no limit of ours is in the request", strstr(g_sent, "maxOutputTokens") == NULL);
    is_cut("cut while still thinking", LLM_PROVIDER_GEMINI, GEMINI("", "MAX_TOKENS"), "its own");
    is_whole("a finished answer", LLM_PROVIDER_GEMINI,
             GEMINI("\"content\":{\"parts\":[{\"text\":\"Once\"}]},", "STOP"), "end_turn");

    section("a limit that was chosen applies to all of them");
    setenv("PIXELGO_MAX_OUTPUT_TOKENS", "300", 1);
    is_cut("Claude", LLM_PROVIDER_ANTHROPIC, CLAUDE(TEXT, "max_tokens"), "300 output tokens");
    ok("  asked for", strstr(g_sent, "\"max_tokens\":300") != NULL);
    is_cut("OpenAI", LLM_PROVIDER_OPENAI, OPENAI("\"content\":\"Once\"", "length"), "300 output tokens");
    ok("  asked for", strstr(g_sent, "\"max_completion_tokens\":300") != NULL);
    is_cut("Gemini", LLM_PROVIDER_GEMINI,
           GEMINI("\"content\":{\"parts\":[{\"text\":\"Once\"}]},", "MAX_TOKENS"), "300 output tokens");
    ok("  asked for", strstr(g_sent, "\"maxOutputTokens\":300") != NULL);
}

static void run(const char *reply, job_t *job) {
    char id[JOB_ID_LEN];
    g_reply = reply;
    memset(job, 0, sizeof(*job));
    if (!job_start_flow("w", "t.flow", "t", 0, id)) { ok("the job starts", 0); return; }
    for (int i = 0; i < 500; i++) {
        if (job_get(id, job) && job->status != JOB_RUNNING) break;
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        usleep(20 * 1000);
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "cp jobs/%s.events last.events", id);
    if (system(cmd) != 0) ok("there is a live log", 0);
}

static int has(const char *path, const char *text) {
    static char buf[65536];
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0;
    fclose(f);
    return strstr(buf, text) != NULL;
}

static void test_a_graph(void) {
    static workspace_t ws;
    static job_t job;
    section("a graph whose first agent is cut");
    ok("a workspace", workspace_create(&ws, "w", "workspaces"));
    agent_t a = agent_of("writer", LLM_PROVIDER_ANTHROPIC), b = agent_of("reader", LLM_PROVIDER_ANTHROPIC);
    snprintf(a.cfg.ai.tools[0], sizeof(a.cfg.ai.tools[0]), "write_file");
    a.cfg.ai.tool_count = 1;
    ok("two agents", workspace_add_agent(&ws, &a) && workspace_add_agent(&ws, &b));
    FILE *f = fopen("t.flow", "w");
    if (f) { fputs("entry writer\nnode writer\nnode reader\nedge writer -> reader\nedge reader -> END\n", f); fclose(f); }

    run(CLAUDE(TEXT, "end_turn"), &job);
    ok("a whole answer goes through", job.status == JOB_DONE && has("last.events", "\"node\":\"reader\""));

    run(CLAUDE(TEXT, "max_tokens"), &job);
    ok("a cut one fails", job.status == JOB_FAILED);
    ok("naming the agent and the limit", strstr(job.error, "writer: the answer was cut at the limit of 300") != NULL);
    ok("so does the live log", has("last.events", "node_failed") && has("last.events", "limit of 300 output tokens"));
    ok("the reader never started", !has("last.events", "\"node\":\"reader\""));
    ok("the half is not left as an answer", access("workspaces/w/agents/writer/_output.txt", F_OK) != 0);

    cJSON *r = cJSON_Parse(job.result);
    cJSON *n = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(r, "nodes"), 0);
    cJSON *t = cJSON_GetObjectItemCaseSensitive(r, "total_output_tokens");
    ok("the tokens are in the total", t && t->valuedouble == 300);
    ok("the node says why", cJSON_IsString(cJSON_GetObjectItemCaseSensitive(n, "error")));
    n = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(r, "nodes"), 1);
    n = cJSON_GetObjectItemCaseSensitive(n, "output");
    ok("the reader does not show its answer from the run before", n && n->valuestring[0] == 0);
    cJSON_Delete(r);

    run(CLAUDE(CALL, "max_tokens"), &job);
    ok("a tool call that was cut fails too", job.status == JOB_FAILED);
    ok("and was not run", !has("last.events", "tool_call")
       && access("workspaces/w/shared/x.txt", F_OK) != 0);

    run(CLAUDE(TEXT, "end_turn"), &job);
    ok("the next run is not held back by it", job.status == JOB_DONE && job.error[0] == 0);
}

int main(void) {
    char dir[] = "/tmp/pixelgo_limit_XXXXXX";
    if (!mkdtemp(dir) || chdir(dir) != 0) { ok("a temporary directory", 0); return t_report("output_limit"); }
    setenv("ANTHROPIC_API_KEY", "x", 1);
    setenv("OPENAI_API_KEY", "x", 1);
    setenv("GEMINI_API_KEY", "x", 1);
    test_the_setting();
    test_each_provider();
    test_a_graph();
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (chdir("/") != 0 || system(cmd) != 0) ok("could not clean up", 0);
    return t_report("output_limit");
}
