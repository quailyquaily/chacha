#ifndef CHACHA_H
#define CHACHA_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct chacha_client chacha_client;
typedef enum {
    CHACHA_OK, CHACHA_CONFIG, CHACHA_UNSUPPORTED, CHACHA_MEMORY, CHACHA_NETWORK,
    CHACHA_TLS, CHACHA_TIMEOUT, CHACHA_CANCELLED, CHACHA_HTTP, CHACHA_PROTOCOL,
    CHACHA_CALLBACK
} chacha_code;

typedef struct {
    chacha_code code;
    int http_status, callback_code;
    char message[256];
} chacha_error;

// Strings in config, requests and messages are NUL-terminated UTF-8.
// A zero-initialized config uses OpenAI, the system CA file and 60 seconds.
typedef struct {
    const char *base_url, *api_key, *provider, *ca_file;
    int timeout_ms;
    const char *azure_deployment, *azure_api_version;
    const char *model, *cloudflare_account_id;
    const char *aws_region, *aws_access_key_id, *aws_secret_access_key, *aws_session_token;
} chacha_config;

typedef struct {
    size_t index;
    const char *id, *name, *arguments, *thought_signature;
} chacha_tool_call;

typedef struct {
    const char *name, *description, *parameters_json;
    const bool *strict;
    const char *cache_ttl;
} chacha_tool;

typedef struct {
    const char *role, *content;
    const char *tool_call_id, *reasoning_content, *encrypted_content;
    const chacha_tool_call *tool_calls;
    size_t tool_call_count;
    bool cache_breakpoint;
    const char *cache_ttl; // Anthropic/Bedrock: 5m or 1h.
    const char *image_base64, *image_mime_type, *image_url;
    const char *anthropic_content_json; // Assistant replay array, replaces text and calls.
} chacha_message;

typedef struct {
    bool present;
    uint64_t prompt_tokens, completion_tokens, total_tokens;
    uint64_t cached_tokens, cache_write_tokens;
    const char *currency; // NULL when no estimate is available.
    double cost;
} chacha_usage;

typedef struct {
    size_t index;
    const char *text, *finish_reason, *reasoning_content, *encrypted_content, *refusal;
    const char *reasoning_summary;
    size_t text_len;
    chacha_tool_call *tool_calls;
    size_t tool_call_count;
} chacha_choice;

typedef struct {
    // Concatenated choice text and normalized finish reason, owned by this result.
    char *text;
    size_t text_len;
    char *finish_reason;
    chacha_usage usage;
    char *model, *id;
    char *anthropic_content_json; // Owned replay blocks including thinking signatures.
    chacha_choice *choices;
    size_t choice_count;
    char **raw;
    size_t raw_count;
    bool emulated, dropped_unknown_tools;
} chacha_result;

// Event and all pointers are borrowed until the callback returns.
// A nonzero return stops the request and is copied to error.callback_code.
typedef struct {
    const char *text;
    size_t text_len;
    bool done;
    const char *finish_reason;
    chacha_usage usage;
    const char *reasoning_delta;
    bool reasoning_is_summary;
    const chacha_tool_call *tool_delta;
    const char *raw;
} chacha_event;

typedef enum { CHACHA_OFF, CHACHA_FALLBACK, CHACHA_FORCE } chacha_emulation;

typedef struct {
    const double *temperature, *top_p, *presence_penalty, *frequency_penalty;
    const int *max_tokens, *reasoning_budget;
    bool max_tokens_include_reasoning, reasoning_details, discard_raw;
    const char *user, *reasoning_effort, *raw_json, *inference_provider;
    const char *const *stop;
    size_t stop_count;
    const char *azure_raw_json; // Nonempty object replaces raw_json for Azure.
} chacha_options;

typedef struct {
    const char *provider, *model;
    const chacha_message *messages;
    size_t message_count;
    int (*on_stream)(void *context, const chacha_event *event);
    void *context;
    const int *cancel_fd; // Optional borrowed pollable fd, readable means cancel.
    chacha_options options;
    const chacha_tool *tools;
    size_t tool_count;
    const char *tool_choice; // auto, none, required, or a function name.
    chacha_emulation emulation;
} chacha_request;

// Config strings are copied. Calls are synchronous. Independent clients can run concurrently.
// Both constructors return NULL on failure. Error storage is optional.
chacha_client *chacha_client_new(const chacha_config *config, chacha_error *error);
void chacha_client_free(chacha_client *client);
// Borrowed non-secret fields, valid until client destruction.
typedef struct { const char *provider, *model, *base_url; } chacha_config_view;
chacha_config_view chacha_get_config(const chacha_client *client);
chacha_client *chacha_client_from_env(const char *provider, chacha_error *error);
// Request data is borrowed for the call. A successful result outlives the client.
chacha_result *chacha_chat(const chacha_client *client, const chacha_request *request,
                           chacha_error *error);
typedef struct {
    char *id, *display_name, *description, *owned_by, *raw_json;
    uint64_t input_token_limit, output_token_limit;
} chacha_model;

typedef struct {
    size_t count;
    chacha_model *items;
} chacha_models;

// The caller owns the list, including all model strings.
chacha_models *chacha_list_models(const chacha_client *client, const char *provider, chacha_error *error);
void chacha_models_free(chacha_models *models);
// Count input without generating a completion or invoking stream callbacks.
bool chacha_supports_count_tokens(const chacha_client *client, const char *provider);
bool chacha_count_tokens(const chacha_client *client, const chacha_request *request,
                         uint64_t *input_tokens, chacha_error *error);
bool chacha_estimate(const char *provider, const char *model, chacha_usage *usage);
void chacha_result_free(chacha_result *result);
#endif
