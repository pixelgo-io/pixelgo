#include "test.h"
#include "history.h"
#include "agent.h"
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

/*
 * A node's conversation is scoped to the graph run it is taking part in.
 *
 * Three things have to be true at once, and they pull against each other:
 *
 *   1. A node reached twice in one run continues its conversation, or a
 *      review loop is two unrelated reviews.
 *   2. Two different runs of the same graph do not see each other, or
 *      yesterday's draft turns up in today's article.
 *   3. None of this touches the agent's own chat history, which belongs to a
 *      person and is not ours to delete.
 *
 * The third is the one that would be a data-loss bug rather than a
 * disappointment: the orchestrator deletes the run's conversation when a graph
 * finishes, and if that reached the chat history it would be throwing away
 * somebody's conversation on every successful run.
 */

#define DIR_BASE "t_hist_scope_dir"

static agent_t mk(const char *id, const char *run_id) {
    agent_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.type = AGENT_TYPE_AI;
    snprintf(a.dir, sizeof(a.dir), DIR_BASE);
    if (run_id) snprintf(a.run_id, sizeof(a.run_id), "%s", run_id);
    return a;
}

static cJSON *one_message(const char *text) {
    cJSON *arr = cJSON_CreateArray();
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "assistant");
    cJSON_AddStringToObject(m, "content", text);
    cJSON_AddItemToArray(arr, m);
    return arr;
}

static const char *first_text(cJSON *arr) {
    if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) < 1) return NULL;
    cJSON *m = cJSON_GetArrayItem(arr, 0);
    cJSON *c = cJSON_GetObjectItem(m, "content");
    return cJSON_IsString(c) ? c->valuestring : NULL;
}

static int file_there(const char *name) {
    char path[512];
    snprintf(path, sizeof(path), DIR_BASE "/%s", name);
    struct stat st;
    return stat(path, &st) == 0;
}

static void clean(void) {
    char path[512];
    const char *names[] = {
        "_history.json",
        "_history-run-one.json",
        "_history-run-two.json",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), DIR_BASE "/%s", names[i]);
        unlink(path);
    }
    rmdir(DIR_BASE);
}

/* --- the file a run writes to -------------------------------------------- */

static void test_a_run_writes_to_its_own_file(void) {
    section("a run's conversation goes to a file named after the run");

    agent_t a = mk("writer", "run-one");
    cJSON *msgs = one_message("first draft");
    ok("it saves", history_save(&a, msgs));
    cJSON_Delete(msgs);

    ok("the run's file exists", file_there("_history-run-one.json"));
    /* The chat history must not be created as a side effect of a graph run. */
    ok("and the chat history was not touched", !file_there("_history.json"));
}

static void test_the_same_run_continues(void) {
    section("the same run reads back what it wrote");

    agent_t a = mk("writer", "run-one");
    cJSON *back = history_load(&a);
    const char *text = first_text(back);
    ok("the message is there", text != NULL);
    if (text) ok("and it is the one that was written",
                 strcmp(text, "first draft") == 0);
    cJSON_Delete(back);
}

static void test_another_run_sees_nothing(void) {
    section("a different run starts clean");

    agent_t a = mk("writer", "run-two");
    cJSON *back = history_load(&a);
    ok("it is an array", cJSON_IsArray(back));
    /*
     * Empty, not a copy. Two runs of the same graph are two separate pieces of
     * work, and the second must not open with the first one's draft already in
     * its context - it would cost tokens and it would bias the result.
     */
    eq_int("and it is empty", cJSON_GetArraySize(back), 0);
    cJSON_Delete(back);
}

static void test_the_chat_is_a_separate_conversation(void) {
    section("the agent's own chat history is untouched by runs");

    agent_t chat = mk("writer", NULL);
    cJSON *msgs = one_message("a person said this");
    ok("the chat history saves", history_save(&chat, msgs));
    cJSON_Delete(msgs);

    ok("the chat file exists", file_there("_history.json"));
    ok("and the run's file is still there too",
       file_there("_history-run-one.json"));

    /* Each reads its own. */
    cJSON *c = history_load(&chat);
    const char *ct = first_text(c);
    ok("the chat reads the chat", ct && strcmp(ct, "a person said this") == 0);
    cJSON_Delete(c);

    agent_t run = mk("writer", "run-one");
    cJSON *r = history_load(&run);
    const char *rt = first_text(r);
    ok("the run reads the run", rt && strcmp(rt, "first draft") == 0);
    cJSON_Delete(r);
}

/* --- the clean-up at the end of a run ------------------------------------ */

static void test_clearing_a_run_leaves_the_chat_alone(void) {
    section("clearing a run's conversation does not delete the chat");

    agent_t run = mk("writer", "run-one");
    ok("the run's history is cleared", history_reset(&run));

    ok("the run's file is gone", !file_there("_history-run-one.json"));
    /*
     * This is the assertion that matters most in this file. The orchestrator
     * calls history_reset at the end of every successful graph run. If that
     * reached the chat history, every successful run would throw away a
     * conversation that belongs to a person.
     */
    ok("and the chat history is still there", file_there("_history.json"));

    cJSON *c = history_load(&run);
    eq_int("the cleared run now reads empty", cJSON_GetArraySize(c), 0);
    cJSON_Delete(c);

    agent_t chat = mk("writer", NULL);
    cJSON *k = history_load(&chat);
    const char *kt = first_text(k);
    ok("and the chat still reads what it had",
       kt && strcmp(kt, "a person said this") == 0);
    cJSON_Delete(k);
}

static void test_clearing_the_chat_is_still_possible(void) {
    section("and the chat can still be cleared on purpose");

    agent_t chat = mk("writer", NULL);
    ok("it clears", history_reset(&chat));
    ok("the chat file is gone", !file_there("_history.json"));
}

int main(void) {
    clean();
    if (mkdir(DIR_BASE, 0755) != 0 && errno != EEXIST) {
        ok("could not create the test directory - skipped", 1);
        return t_report("history_scope");
    }

    test_a_run_writes_to_its_own_file();
    test_the_same_run_continues();
    test_another_run_sees_nothing();
    test_the_chat_is_a_separate_conversation();
    test_clearing_a_run_leaves_the_chat_alone();
    test_clearing_the_chat_is_still_possible();

    clean();
    return t_report("history_scope");
}
