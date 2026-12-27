#ifndef PROVIDER_H
#define PROVIDER_H

#include "agent.h"
#include "cJSON.h"
#include "usage.h"

/*
 * Abstraction layer over the LLM providers (Anthropic, OpenAI, Gemini).
 *
 * ai_loop.c builds a conversation in an internal NEUTRAL format (messages +
 * tools, as cJSON nodes) and sends it through provider_call(). Each provider
 * adapter translates the neutral format to/from its specific API:
 *
 *   - different endpoint         (api.anthropic.com vs api.openai.com vs Google)
 *   - different authentication   (x-api-key vs Bearer vs ?key=)
 *   - different request format   (separate system vs system message vs systemInstruction)
 *   - different tool_call format in the response (content[] vs tool_calls[] vs functionCall)
 *
 * ai_loop does NOT know which provider is underneath - it speaks only the neutral
 * format, defined below.
 *
 * NEUTRAL FORMAT (identical to what we already used for Anthropic, chosen as the
 * "lingua franca"):
 *
 *   messages: an array of messages, each { role, content[] } where content[] is an
 *     array of blocks, each of type:
 *       { type:"text", text:"..." }
 *       { type:"tool_use", id:"...", name:"...", input:{...} }
 *       { type:"tool_result", tool_use_id:"...", content:"...", is_error?:bool }
 *
 *   tools: an array of { name, description, input_schema (JSON Schema) }
 *
 *   neutral response (provider_response_t): normalized by each adapter to:
 *       stop_reason: "tool_use" | "end_turn" | "cut" | "error"
 *       content[]  : the same format as above (text + tool_use blocks)
 */

/* The largest request we send. */
#define PROVIDER_RESPONSE_MAX 262144

/* The largest response we read: room for PROVIDER_OUTPUT_TOKENS_MAX tokens. */
#define PROVIDER_ANSWER_MAX (1024 * 1024)

/*
 * How many tokens one answer may have, thinking included.
 *
 * It is a ceiling, not a reservation: only what the model writes is paid for.
 * What it protects from is a model that does not stop. The default leaves room
 * for a long article and is about what fits in ten minutes, the longest an
 * answer that is not streamed should take.
 */
#define PROVIDER_OUTPUT_TOKENS     20000
#define PROVIDER_OUTPUT_TOKENS_MAX 64000

/* The limit in effect: PIXELGO_MAX_OUTPUT_TOKENS or the default. `chosen` (may be
   NULL) receives 1 when it comes from the environment. */
int provider_max_output_tokens(int *chosen);

/* Translates the textual provider name ("anthropic"/"openai"/"gemini") into the enum. */
llm_provider_id_t provider_from_string(const char *s);

/* The textual name of a provider (for config/log). */
const char *provider_to_string(llm_provider_id_t id);

/* The name of the environment variable holding the API key for the given provider. */
const char *provider_env_key(llm_provider_id_t id);

/*
 * Does this error message mean "the request was too long"?
 *
 * A length rejection arrives as an ordinary 400 whose only distinguishing
 * mark is the provider's own wording, and the three APIs word it
 * differently - "prompt is too long", "maximum context length",
 * "exceeds the maximum number of tokens". So this is a heuristic over known
 * phrasings, not a protocol feature, and it may stop recognising a message
 * the day a provider rewords one.
 *
 * It is used only to decide whether to compact the history and try once
 * more. A false negative costs the run as it would have been lost anyway;
 * a false positive costs one wasted iteration. Neither can produce a wrong
 * answer, which is why a heuristic is acceptable here and would not be in
 * the budget itself.
 */
int provider_error_is_too_long(const char *error);

/* The result of a call, already NORMALIZED to the neutral format.
   content is a cJSON array owned by the caller (must be cJSON_Delete()d). */
typedef struct {
    int ok;                       /* 1 = success, 0 = error                    */
    char stop_reason[32];         /* "tool_use" | "end_turn" | "cut" | "error" */
    cJSON *content;               /* array of neutral blocks (text/tool_use)   */
    char error[512];              /* the message if ok==0, or why it was cut   */
    usage_t usage;                /* tokens consumed + cost (normalized)       */
} provider_response_t;

/*
 * "cut" means the model was stopped before it finished: ok is 1 and the usage is
 * there, because the tokens were spent, but the content is half of something. It
 * is not an answer, and a tool call in it may have half of its input.
 */

/*
 * Performs a call to the agent's provider.
 *   agent         - for provider, model, system_prompt (config)
 *   messages      - cJSON array of messages in the neutral format
 *   tools         - cJSON array of tool definitions in the neutral format ("[]" ok)
 *   out           - the normalized response (content must be freed by the caller)
 * Returns 0 on success (out->ok==1), -1 on error (out->ok==0, out->error set).
 */
int provider_call(const agent_t *agent, const cJSON *messages, const cJSON *tools,
                  provider_response_t *out);

/* Frees the resources owned by a provider_response_t (content). */
void provider_response_free(provider_response_t *resp);

#endif
