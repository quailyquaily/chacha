#pragma once
#include "chacha/chacha.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct {
    char *data;
    size_t len, cap;
} buffer;

typedef struct call call;
struct chacha_client {
    bool custom_base;
    const char *subscription,*codex_account,*claude_user,*claude_version;
    char session_id[37],request_id[37];
    char *model, *base_url, *account, *region, *access, *secret, *token;
    char *deployment, *api_version;
    char *host, *path, *key, *provider, *ca_file;
    int port, timeout;
    // The transport passes raw HTTP bytes to http_feed, stopping on nonzero.
    int (*exchange)(call *, const char *, size_t);
};

struct call {
    struct service *service;
    const chacha_client *client;
    const chacha_request *req;
    chacha_error *err;
    chacha_result *result;
    long deadline;
    const char *provider;
    buffer line, event, json;
    bool done, unpriced, responses, event_stream, anthropic;
    struct yyjson_mut_doc *blocks;
    buffer delta, signature;
    size_t block_index;
    bool block_open, partial_tool, gemini, cloudflare, bedrock;
    size_t parts;
    int last_part;
    uint64_t thoughts;
    buffer frame;
    char event_type[64],cache_session[257];
    uint64_t *count;
    chacha_models *models;
    char **cursors;
    size_t pages;
    bool more;
    size_t raw_cap, text_cap[128];
    const chacha_usage *prefix;
    const char *raw;
    struct {
        enum { STATUS, HEADERS, FIXED, UNTIL_CLOSE, CHUNK_SIZE, CHUNK_DATA,
               CHUNK_CR, CHUNK_LF, TRAILERS, COMPLETE } state;
        char line[8192];
        size_t len, header_size, left, received;
        bool chunked, has_length;
    } http;
};

int cc_fail(call *c, chacha_code code, const char *msg);
int cc_append(call *c, buffer *b, const char *p, size_t n, size_t limit);
long cc_now(void);
int cc_uuid(call *c,char *dst);
int cc_check(call *c);
int cc_https(call *c, const char *wire, size_t len);
// -1 on error, 0 for more bytes, 1 at the protocol boundary.
int http_feed(call *c, const char *data, size_t n);
int http_eof(call *c);
int cc_models(call *c);
int cc_body(call *c, const char *data, size_t n);
int cc_finish(call *c);
int cc_bedrock_send(call *c,const char *data,size_t len);
int cc_bedrock_stream(call *c,const char *data,size_t len);
char *cc_gemini_payload(call *c,size_t *len);
char *cc_cloudflare_payload(call *c,size_t *len);
char *cc_anthropic_payload(call *c, size_t *len);
char *cc_payload(call *c, size_t *len);

void cc_free_choices(chacha_result *r);
void cc_merge_usage(chacha_usage *dst, const chacha_usage *src);
chacha_result *cc_once(const chacha_client *cl, const chacha_request *req, chacha_error *err,
                       long deadline, const chacha_usage *prefix);
chacha_result *cc_emulate(const chacha_client *cl, const chacha_request *q, chacha_error *err, long deadline);
