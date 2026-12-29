#include "internal.h"
#include <assert.h>
#include <unistd.h>

typedef struct {
    const char *response;
    size_t step;
    int events, stop;
} fixture;

static int transport(call *c, const char *wire, size_t len) {
    fixture *f = c->req->context;
    assert(strlen(wire) == len);
    assert(strstr(wire, "POST /v1/chat/completions HTTP/1.1\r\n"));
    assert(strstr(wire, "Host: localhost:8080\r\n"));
    assert(strstr(wire, "Authorization: Bearer test\r\n"));
    assert((strstr(wire, "\"include_usage\":true") != NULL) == (c->req->on_stream != NULL));
    assert(strstr(wire, "\"model\":\"demo\""));
    size_t left = strlen(f->response);
    const char *p = f->response;
    while (left) {
        size_t n = left < f->step ? left : f->step;
        int rc = http_feed(c, p, n);
        if (rc) return rc;
        p += n;
        left -= n;
    }
    return http_eof(c);
}

static int collect(void *ctx, const chacha_event *ev) {
    fixture *f = ctx;
    ++f->events;
    if (f->stop) return f->stop;
    if (ev->done) {
        assert(f->events == 3 && !strcmp(ev->finish_reason, "stop"));
        assert(ev->usage.total_tokens == 10);
    } else {
        const char *want = f->events == 1 ? "你" : "好!";
        assert(strlen(want) == ev->text_len && !memcmp(want, ev->text, ev->text_len));
    }
    return 0;
}

static void load(const char *path, char *data) {
    FILE *fp = fopen(path, "rb");
    assert(fp);
    size_t n = fread(data, 1, 2047, fp);
    assert(n && n < 2047);
    data[n] = 0;
    fclose(fp);
}

static void verify(chacha_result *r, chacha_error err) {
    if (!r) fprintf(stderr, "error %d %s\n", err.code, err.message);
    assert(r && !strcmp(r->text, "你好!") && r->text_len == 7);
    assert(!strcmp(r->finish_reason, "stop"));
    assert(r->usage.present && r->usage.prompt_tokens == 8 &&
           r->usage.completion_tokens == 2 && r->usage.total_tokens == 10);
    chacha_result_free(r);
}

#define OK "HTTP/1.1 200 OK\r\n"
#define BODY OK "\r\n"
#define CHUNK OK "Transfer-Encoding: chunked\r\n\r\n"

int main(void) {
    char key[] = "test";
    chacha_config cfg = {.base_url="https://localhost:8080/v1/", .api_key=key, .provider="other"};
    chacha_error err;
    chacha_client *cl = chacha_client_new(&cfg, &err);
    assert(cl);
    cl->exchange = transport;
    key[0] = 'X';
    chacha_message m = {.role="user", .content="hello"};
    fixture f = {.step=1};
    chacha_request q = {.model="demo", .messages=&m, .message_count=1, .context=&f};
    assert(!chacha_chat(cl, &q, &err) && err.code == CHACHA_UNSUPPORTED);
    q.provider = "openai";
    char json[2048], sse[2048], response[4096];
    load("tests/fixtures/chat.json", json);
    load("tests/fixtures/chat.sse", sse);
    f.response = response;
    snprintf(response, sizeof(response), OK "Content-Length: %zu\r\n\r\n%s", strlen(json), json);
    chacha_result *r = chacha_chat(cl, &q, &err);
    verify(r, err);
    snprintf(response, sizeof(response), CHUNK "%zx;test=1\r\n%s\r\n0\r\nX-Test: ok\r\n\r\n",
             strlen(json), json);
    r = chacha_chat(cl, &q, &err);
    verify(r, err);
    q.on_stream = collect;
    snprintf(response, sizeof(response), CHUNK "%zx\r\n%s\r\n0\r\n\r\n", strlen(sse), sse);
    for (size_t step = 1; step < 2048; step *= 3) {
        f.step = step;
        f.events = 0;
        r = chacha_chat(cl, &q, &err);
        verify(r, err);
        assert(f.events == 3);
    }
    f.stop = 42;
    f.events = 0;
    assert(!chacha_chat(cl, &q, &err) && err.code == CHACHA_CALLBACK);
    assert(err.callback_code == 42 && f.events == 1);
    f.stop = f.events = 0;
    *strstr(sse, "data: [DONE]") = 0;
    snprintf(response, sizeof(response), BODY "%s", sse);
    r = chacha_chat(cl, &q, &err);
    verify(r, err);
    const struct {const char *wire; chacha_code code; int status;} failures[] = {
        {"HTTP/1.1 401 Unauthorized\r\n\r\n{\"error\":{\"message\":\"bad key\"}}", CHACHA_HTTP, 401},
        {"HTTP/1.1 429 Limited\r\nContent-Length: 0\r\n\r\n", CHACHA_HTTP, 429},
        {BODY "data: {bad}\r\n\r\n", CHACHA_PROTOCOL, 200},
        {BODY "data: {\"choices\":[{\"delta\":{}}]}\n\n", CHACHA_PROTOCOL, 200},
        {BODY "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{}]}}]}\n\n", CHACHA_PROTOCOL, 200},
        {OK "Content-Length: 15\r\n\r\nabc", CHACHA_PROTOCOL, 200},
        {CHUNK "3\r\na", CHACHA_PROTOCOL, 200},
        {OK "Content-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n", CHACHA_PROTOCOL, 200},
    };
    f.events = 0;
    for (size_t i = 0; i < sizeof(failures)/sizeof(*failures); ++i) {
        f.response = failures[i].wire;
        assert(!chacha_chat(cl, &q, &err));
        assert(err.code == failures[i].code && err.http_status == failures[i].status);
        if (!i) assert(!strcmp(err.message, "bad key"));
        assert(!f.events);
    }
    int pipes[2];
    assert(!pipe(pipes) && write(pipes[1], "x", 1) == 1);
    q.cancel_fd = pipes;
    assert(!chacha_chat(cl, &q, &err) && err.code == CHACHA_CANCELLED);
    close(pipes[0]);
    close(pipes[1]);
    chacha_client_free(cl);
    puts("offline chat OK");
}
