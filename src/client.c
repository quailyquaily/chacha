#include "internal.h"
#include <poll.h>
#include <time.h>

long cc_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int cc_fail(call *c, chacha_code code, const char *msg) {
    c->err->code = code;
    snprintf(c->err->message, sizeof(c->err->message), "%s", msg);
    return -1;
}

int cc_check(call *c) {
    if (cc_now() >= c->deadline) return cc_fail(c, CHACHA_TIMEOUT, "request timed out");
    if (c->req->cancel_fd) {
        struct pollfd p = {*c->req->cancel_fd, POLLIN, 0};
        if (poll(&p, 1, 0) > 0) return cc_fail(c, CHACHA_CANCELLED, "request cancelled");
    }
    return 0;
}

int cc_append(call *c, buffer *b, const char *p, size_t n, size_t limit) {
    if (n > limit - b->len) return cc_fail(c, CHACHA_PROTOCOL, "buffer limit exceeded");
    size_t need = b->len + n + 1;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap : 128;
        while (cap < need) cap *= 2;
        if (cap > limit+1) cap = limit+1;
        char *data = realloc(b->data, cap);
        if (!data) return cc_fail(c, CHACHA_MEMORY, "buffer allocation failed");
        b->data = data;
        b->cap = cap;
    }
    if (n) memcpy(b->data+b->len, p, n);
    b->len += n;
    b->data[b->len] = 0;
    return 0;
}

void chacha_client_free(chacha_client *client) {
    if (!client) return;
    free(client->deployment);
    free(client->api_version);
    free(client->host);
    free(client->path);
    free(client->key);
    free(client->provider);
    free(client->ca_file);
    free(client);
}

chacha_client *chacha_client_new(const chacha_config *cfg, chacha_error *error) {
    chacha_error local;
    if (!error) error = &local;
    *error = (chacha_error){0};
    const chacha_config defaults = {0};
    if (!cfg) cfg = &defaults;
    const char *url = cfg->base_url ? cfg->base_url : "https://api.openai.com/v1";
    const char *key = cfg->api_key ? cfg->api_key : "";
    if (strncmp(url, "https://", 8) || strlen(url) > 4096 || strpbrk(url, "?#") ||
        strlen(key) > 8192 || cfg->timeout_ms < 0) goto invalid;
    for (const char *s = url; *s; s++) if (*s <= ' ' || *s == 127) goto invalid;
    for (const char *s = key; *s; s++) if (*s <= ' ' || *s == 127) goto invalid;
    const char *deployment = cfg->azure_deployment ? cfg->azure_deployment : "";
    const char *version = cfg->azure_api_version && *cfg->azure_api_version ?
                          cfg->azure_api_version : "2024-08-01-preview";
    const char *safe = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-";
    if (strlen(deployment)>255 || deployment[strspn(deployment,safe)] ||
        !strcmp(deployment,".") || !strcmp(deployment,"..") ||
        strlen(version)>64 || version[strspn(version,safe)]) goto invalid;
    const char *host = url+8;
    size_t n = strspn(host, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-");
    if (!n || n > 253) goto invalid;
    const char *path = host+n;
    long port = 443;
    if (*path == ':') {
        char *end;
        port = strtol(path+1, &end, 10);
        if (port < 1 || port > 65535 || path[1] == '+') goto invalid;
        path = end;
    }
    if (*path && *path != '/') goto invalid;
    size_t plen = strlen(path);
    while (plen && path[plen-1] == '/') --plen;
    chacha_client *client = calloc(1, sizeof(*client));
    if (client) {
        const char *ca = cfg->ca_file ? cfg->ca_file : getenv("SSL_CERT_FILE");
        client->custom_base = cfg->base_url != NULL;
        client->deployment = strdup(deployment);
        client->api_version = strdup(version);
        client->host = strndup(host, n);
        client->path = strndup(path, plen);
        client->port = port;
        client->timeout = cfg->timeout_ms ? cfg->timeout_ms : 60000;
        client->provider = strdup(cfg->provider && *cfg->provider ? cfg->provider : "openai");
        client->key = strdup(key);
        client->ca_file = strdup(ca ? ca : "/etc/ssl/certs/ca-certificates.crt");
        client->exchange = cc_https;
        if (client->deployment && client->api_version && client->host && client->path && client->key && client->provider && client->ca_file)
            return client;
        chacha_client_free(client);
    }
    error->code = CHACHA_MEMORY;
    strcpy(error->message, "client allocation failed");
    return NULL;
invalid:
    error->code = CHACHA_CONFIG;
    strcpy(error->message, "invalid HTTPS URL, key or timeout");
    return NULL;
}

void chacha_result_free(chacha_result *result) {
    if (!result) return;
    cc_free_choices(result);
    free(result->id);
    free(result->model);
    for (size_t i=0; i<result->raw_count; ++i) free(result->raw[i]);
    free(result->raw);
    free(result);
}

static int exchange(call *c) {
    const chacha_client *cl = c->client;
    const chacha_request *q = c->req;
    if (c->models) {
        if (!strcmp(c->provider,"azure")) return cc_fail(c,CHACHA_UNSUPPORTED,"Azure catalog unsupported");
        if (!*cl->key) return cc_fail(c,CHACHA_CONFIG,"catalog requires an API key");
        char wire[16384], port[8]="";
        if (cl->port!=443) snprintf(port,sizeof(port),":%d",cl->port);
        int n=snprintf(wire,sizeof(wire),"GET %s/models HTTP/1.1\r\nHost: %s%s\r\n"
                       "Authorization: Bearer %s\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
                       cl->path,cl->host,port,cl->key);
        if (n<0 || (size_t)n>=sizeof(wire)) return cc_fail(c,CHACHA_CONFIG,"catalog headers too large");
        return cl->exchange(c,wire,n);
    }
    if (!q->model || !*q->model || (!c->responses && !q->message_count))
        return cc_fail(c, CHACHA_CONFIG, "model and messages required");
    if (cc_check(c)) return -1;
    size_t len;
    char *body = cc_payload(c, &len);
    if (!body) return -1;
    if (len > 16*1024*1024) {
        free(body);
        return cc_fail(c, CHACHA_CONFIG, "request too large");
    }
    char port[8] = "";
    if (cl->port != 443) snprintf(port, sizeof(port), ":%d", cl->port);
    size_t cap = len + 16384;
    char *wire = malloc(cap);
    if (!wire) {
        free(body);
        return cc_fail(c, CHACHA_MEMORY, "HTTP allocation failed");
    }
    const char *endpoint = c->count ? "/responses/input_tokens" :
                           c->responses ? "/responses" : "/chat/completions";
    const char *auth = "Authorization: Bearer ";
    char azure_path[512];
    if (!strcmp(c->provider,"azure")) {
        snprintf(azure_path,sizeof(azure_path),"/openai/deployments/%s/chat/completions?api-version=%s",
                 cl->deployment,cl->api_version);
        endpoint = azure_path;
        auth = "api-key: ";
    }
    int n = snprintf(wire, cap, "POST %s%s HTTP/1.1\r\nHost: %s%s\r\n"
                     "%s%s%sContent-Type: application/json\r\nAccept: %s\r\n"
                     "Connection: close\r\nContent-Length: %zu\r\n\r\n",
                     cl->path, endpoint, cl->host, port, *cl->key ? auth : "",
                     cl->key, *cl->key ? "\r\n" : "", q->on_stream ? "text/event-stream" : "application/json", len);
    int rc;
    if (n < 0 || (size_t)n + len >= cap) rc = cc_fail(c, CHACHA_CONFIG, "HTTP header too large");
    else {
        memcpy(wire+n, body, len+1);
        rc = cl->exchange(c, wire, n+len);
    }
    free(body);
    free(wire);
    return rc;
}

static chacha_result *perform(const chacha_client *cl, const chacha_request *req, chacha_error *err,
                       long deadline, const chacha_usage *prefix, uint64_t *count, chacha_models *models) {
    *err = (chacha_error){0};
    const char *provider = req->provider && *req->provider ? req->provider : cl->provider;
    if (!strcmp(provider, "doubao")) provider = "ark";
    chacha_client route = *cl;
    call c = {.client=&route, .req=req, .err=err, .deadline=deadline, .prefix=prefix, .provider=provider};
    c.responses = !strcmp(provider,"openai_resp") || !strcmp(provider,"sakana");
    c.count = count;
    c.models = models;
    static const struct { char *name, *host, *path; } routes[] = {
        {"openai_resp", "api.openai.com", "/v1"}, {"sakana", "api.sakana.ai", "/v1"},
        {"azure", NULL, NULL},
        {"openai", "api.openai.com", "/v1"}, {"deepseek", "api.deepseek.com", ""},
        {"deepseek_cn", "api.deepseek.com", ""}, {"xai", "api.x.ai", "/v1"},
        {"groq", "api.groq.com", "/openai/v1"}, {"meta", "api.meta.ai", "/v1"},
        {"ark", "ark.cn-beijing.volces.com", "/api/v3"}
    };
    if (!strcmp(provider,"azure") && (!cl->custom_base || !*cl->deployment || !*cl->key)) {
        cc_fail(&c,CHACHA_CONFIG,"Azure requires endpoint, deployment and api key");
        return NULL;
    }
    bool known = false;
    for (size_t i=0; i<sizeof(routes)/sizeof(*routes); i++) {
        if (strcmp(provider, routes[i].name)) continue;
        known = true;
        if (!cl->custom_base) {
            route.host = routes[i].host;
            route.path = routes[i].path;
        }
        break;
    }
    if (!known) {
        cc_fail(&c, CHACHA_UNSUPPORTED, "unsupported provider");
        return NULL;
    }
    c.result = calloc(1, sizeof(*c.result));
    if (!c.result) {
        cc_fail(&c, CHACHA_MEMORY, "result allocation failed");
        return NULL;
    }
    if (exchange(&c) != 1) {
        chacha_result_free(c.result);
        c.result = NULL;
    }
    free(c.line.data);
    free(c.event.data);
    free(c.json.data);
    return c.result;
}

chacha_result *cc_once(const chacha_client *cl, const chacha_request *req, chacha_error *err,
                       long deadline, const chacha_usage *prefix) {
    chacha_request effective = *req;
    const char *provider = req->provider && *req->provider ? req->provider : cl->provider;
    if (!strcmp(provider,"azure")) effective.model=cl->deployment;
    return perform(cl,&effective,err,deadline,prefix,NULL,NULL);
}

chacha_models *chacha_list_models(const chacha_client *cl, const char *provider, chacha_error *err) {
    chacha_error local;
    if (!err) err=&local;
    *err=(chacha_error){0};
    call c={.err=err};
    if (!cl) {
        cc_fail(&c,CHACHA_CONFIG,"client required");
        return NULL;
    }
    chacha_models *list=calloc(1,sizeof(*list));
    if (!list) {
        cc_fail(&c,CHACHA_MEMORY,"model list allocation failed");
        return NULL;
    }
    chacha_request q={.provider=provider};
    chacha_result *r=perform(cl,&q,err,cc_now()+cl->timeout,NULL,NULL,list);
    if (!r) {
        chacha_models_free(list);
        return NULL;
    }
    chacha_result_free(r);
    return list;
}

bool chacha_supports_count_tokens(const chacha_client *cl, const char *provider) {
    return cl && !strcmp(provider && *provider ? provider : cl->provider,"openai_resp");
}

bool chacha_count_tokens(const chacha_client *cl, const chacha_request *req,
                         uint64_t *tokens, chacha_error *error) {
    chacha_error local;
    if (!error) error=&local;
    *error=(chacha_error){0};
    call c={.err=error};
    if (!cl || !tokens || !req || (req->message_count && !req->messages) || (req->tool_count && !req->tools)) {
        cc_fail(&c,CHACHA_CONFIG,"invalid token counting request");
        return false;
    }
    if (!chacha_supports_count_tokens(cl,req->provider) || (req->tool_count && req->emulation)) {
        cc_fail(&c,CHACHA_UNSUPPORTED,"token counting unavailable");
        return false;
    }
    chacha_request q=*req;
    q.on_stream=NULL;
    chacha_result *r=perform(cl,&q,error,cc_now()+cl->timeout,NULL,tokens,NULL);
    if (!r) return false;
    chacha_result_free(r);
    return true;
}

chacha_result *chacha_chat(const chacha_client *client, const chacha_request *req, chacha_error *error) {
    chacha_error local;
    if (!error) error = &local;
    *error = (chacha_error){0};
    call c = {.err=error};
    if (!client || !req || (req->message_count && !req->messages) ||
        req->message_count >= SIZE_MAX / sizeof(chacha_message) ||
        (req->tool_count && !req->tools) || (req->options.stop_count && !req->options.stop) ||
        (unsigned)req->emulation > CHACHA_FORCE) {
        cc_fail(&c, CHACHA_CONFIG, "invalid client, model, messages or options");
        return NULL;
    }
    long deadline = cc_now() + client->timeout;
    if (req->tool_count && req->emulation != CHACHA_OFF)
        return cc_emulate(client, req, error, deadline);
    return cc_once(client, req, error, deadline, NULL);
}
