#include "internal.h"
#include "yyjson.h"
#include <poll.h>
#include <time.h>
#include <sys/random.h>

int cc_uuid(call *c,char *p) {
    unsigned char b[16];
    if (getrandom(b,sizeof(b),0)!=sizeof(b)) return cc_fail(c,CHACHA_NETWORK,"request ID generation failed");
    b[6]=(b[6]&15)|64;
    b[8]=(b[8]&63)|128;
    for (int i=0;i<16;i++) {
        if (i==4 || i==6 || i==8 || i==10) *p++='-';
        p+=sprintf(p,"%02x",b[i]);
    }
    return 0;
}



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

static const struct { char *name, *host, *path; } routes[] = {
        {"typesafe","api.typesafe.ai","/v1"}, {"jina","api.jina.ai",""},
        {"doubao_speech","openspeech.bytedance.com",""},
        {"gemini","generativelanguage.googleapis.com",""},
        {"cloudflare","api.cloudflare.com","/client/v4"},
        {"minimax","api.minimax.io","/anthropic"},
        {"bedrock",NULL,NULL},
        {"openai_codex","api.openai.com","/v1"},
        {"openai_resp", "api.openai.com", "/v1"}, {"sakana", "api.sakana.ai", "/v1"},
        {"anthropic","api.anthropic.com","/v1"}, {"azure", NULL, NULL},
        {"openai", "api.openai.com", "/v1"}, {"deepseek", "api.deepseek.com", ""},
        {"deepseek_cn", "api.deepseek.com", ""}, {"xai", "api.x.ai", "/v1"},
        {"groq", "api.groq.com", "/openai/v1"}, {"meta", "api.meta.ai", "/v1"},
        {"ark", "ark.cn-beijing.volces.com", "/api/v3"}
    };

static const char *canonical(const char *provider) {
    if (!provider || !*provider) return "openai";
    return !strcmp(provider,"doubao") ? "ark":provider;
}

chacha_config_view chacha_get_config(const chacha_client *cl) {
    if (!cl) return (chacha_config_view){0};
    return (chacha_config_view){cl->provider,!strcmp(cl->provider,"azure") ? cl->deployment:cl->model,cl->base_url};
}

void chacha_client_free(chacha_client *client) {
    if (!client) return;
    free(client->model);
    free(client->base_url);
    free(client->account);
    free(client->region);
    free(client->access);
    free(client->secret);
    free(client->token);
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
    const char *provider=canonical(cfg->provider);
    const char *region=cfg->aws_region ? cfg->aws_region:"";
    const char *account=cfg->cloudflare_account_id ? cfg->cloudflare_account_id:"";
    const char *access=cfg->aws_access_key_id ? cfg->aws_access_key_id:"";
    const char *token=cfg->aws_session_token ? cfg->aws_session_token:"";
    const char *letters="abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_";
    if (strlen(region)>63 || region[strspn(region,letters)] || strlen(account)>256 ||
        account[strspn(account,letters)] || strlen(access)>128 || access[strspn(access,letters)] ||
        strlen(token)>8192) goto invalid;
    for (const char *s=token;*s;s++) if (*s<=' ' || *s==127) goto invalid;
    char endpoint[512]="https://api.openai.com/v1";
    for (size_t i=0;i<sizeof(routes)/sizeof(*routes);i++)
        if (!strcmp(provider,routes[i].name) && routes[i].host)
            snprintf(endpoint,sizeof(endpoint),"https://%s%s",routes[i].host,routes[i].path);
    if (!strcmp(provider,"bedrock"))
        snprintf(endpoint,sizeof(endpoint),"https://bedrock-runtime.%s.amazonaws.com",region);
    const char *url = cfg->base_url ? cfg->base_url:endpoint;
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
    if (!strcmp(provider,"gemini")) {
        const char *suffixes[]={"/openai","/v1beta","/v1"};
        for (int i=0;i<3;i++) {
            size_t k=strlen(suffixes[i]);
            if (plen>=k && !memcmp(path+plen-k,suffixes[i],k)) plen-=k;
        }
    }
    chacha_client *client = calloc(1, sizeof(*client));
    if (client) {
        const char *ca = cfg->ca_file ? cfg->ca_file : getenv("SSL_CERT_FILE");
        client->custom_base = cfg->base_url != NULL;
        client->model=strdup(cfg->model ? cfg->model:"");
        client->base_url=strndup(url,path-url+plen);
        client->account=strdup(account);
        client->region=strdup(region);
        client->access=strdup(access);
        client->secret=strdup(cfg->aws_secret_access_key ? cfg->aws_secret_access_key:"");
        client->token=strdup(token);
        client->deployment = strdup(deployment);
        client->api_version = strdup(version);
        client->host = strndup(host, n);
        client->path = strndup(path, plen);
        client->port = port;
        client->timeout = cfg->timeout_ms ? cfg->timeout_ms : 60000;
        client->provider = strdup(provider);
        client->key = strdup(key);
        client->ca_file = strdup(ca ? ca : "/etc/ssl/certs/ca-certificates.crt");
        client->exchange = cc_https;
        if (client->model && client->base_url && client->account && client->region && client->access && client->secret && client->token &&
            client->deployment && client->api_version && client->host && client->path && client->key && client->provider && client->ca_file)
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
    free(result->anthropic_content_json);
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
        if (!*cl->key) return cc_fail(c,CHACHA_CONFIG,"catalog requires an API key");
        char wire[16384], port[8]="";
        if (cl->port!=443) snprintf(port,sizeof(port),":%d",cl->port);
        do {
            if (cc_check(c)) return -1;
            const char *cursor=c->pages ? c->cursors[c->pages-1]:"";
            char path[4096]="/models";
            const char *auth="Authorization: Bearer ";
            if (c->gemini) {
                snprintf(path,sizeof(path),"/v1beta/models?pageSize=1000%s%s",*cursor ? "&pageToken=":"",cursor);
                auth="x-goog-api-key: ";
            } else if (c->anthropic) {
                snprintf(path,sizeof(path),"/models?limit=1000%s%s",*cursor ? "&after_id=":"",cursor);
                auth="anthropic-version: 2023-06-01\r\nx-api-key: ";
            } else if (c->cloudflare)
                snprintf(path,sizeof(path),"/accounts/%s/ai/models/search?page=%zu&per_page=100",cl->account,c->pages+1);
            int n=snprintf(wire,sizeof(wire),"GET %s%s HTTP/1.1\r\nHost: %s%s\r\n"
                           "%s%s\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
                           cl->path,path,cl->host,port,auth,cl->key);
            if (n<0 || (size_t)n>=sizeof(wire)) return cc_fail(c,CHACHA_CONFIG,"catalog headers too large");
            c->more=false;
            c->http=(typeof(c->http)){0};
            c->json.len=0;
            if (cl->exchange(c,wire,n)!=1) return -1;
        } while (c->more);
        return 1;
    }
    if (!q->model || !*q->model || (!c->responses && !c->cloudflare && !c->count && !q->message_count))
        return cc_fail(c, CHACHA_CONFIG, "model and messages required");
    if (cc_check(c)) return -1;
    for (size_t i=0;i<q->message_count;i++) {
        const chacha_message *m=q->messages+i;
        if (m->image_base64 && m->image_url) return cc_fail(c,CHACHA_CONFIG,"conflicting image inputs");
        if ((m->image_base64 || m->image_url) && (!m->role || strcmp(m->role,"user")))
            return cc_fail(c,CHACHA_CONFIG,"images require user role");
        if (m->cache_ttl && *m->cache_ttl && strcmp(m->cache_ttl,"5m") && strcmp(m->cache_ttl,"1h"))
            return cc_fail(c,CHACHA_CONFIG,"invalid message cache TTL");
        if ((m->cache_ttl && !c->anthropic) || (m->cache_breakpoint && (c->gemini || c->cloudflare)))
            return cc_fail(c,CHACHA_CONFIG,"unsupported cache control");
    }
    for (size_t i=0;i<q->tool_count;i++) {
        const char *ttl=q->tools[i].cache_ttl;
        if (ttl && (!c->anthropic || c->bedrock || (*ttl && strcmp(ttl,"5m") && strcmp(ttl,"1h"))))
            return cc_fail(c,CHACHA_CONFIG,"unsupported tool cache control");
    }
    size_t len;
    char *body = c->gemini ? cc_gemini_payload(c,&len) : c->cloudflare ? cc_cloudflare_payload(c,&len) : c->anthropic ? cc_anthropic_payload(c,&len) : cc_payload(c, &len);
    if (!body) return -1;
    if (len > 16*1024*1024) {
        free(body);
        return cc_fail(c, CHACHA_CONFIG, "request too large");
    }
    if (c->bedrock) {
        int rc=cc_bedrock_send(c,body,len);
        free(body);
        return rc;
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
    if (c->anthropic) {
        endpoint=c->count ? "/messages/count_tokens" : "/messages";
        auth="anthropic-version: 2023-06-01\r\nx-api-key: ";
    }
    char subauth[1200];
    if (cl->subscription && !strcmp(cl->subscription,"claude")) {
        endpoint="/messages?beta=true";
        snprintf(subauth,sizeof(subauth),"anthropic-version: 2023-06-01\r\n"
            "anthropic-beta: claude-code-20250219,oauth-2025-04-20\r\n"
            "User-Agent: claude-cli/%s (external, cli)\r\nX-App: cli\r\n"
            "X-Claude-Code-Session-Id: %s\r\nX-Client-Request-Id: %s\r\nAuthorization: Bearer ",
            cl->claude_version,cl->session_id,cl->request_id);
        auth=subauth;
    } else if (!strcmp(c->provider,"openai_codex")) {
        size_t pos=0;
        if (cl->subscription) pos=snprintf(subauth,sizeof(subauth),"ChatGPT-Account-ID: %s\r\n",cl->codex_account);
        if (*c->cache_session) pos+=snprintf(subauth+pos,sizeof(subauth)-pos,
            "session-id: %s\r\nx-client-request-id: %s\r\n",c->cache_session,c->cache_session);
        strcpy(subauth+pos,"Authorization: Bearer ");
        auth=subauth;
    }
    char native[2048];
    if (c->gemini || c->cloudflare) {
        const char *allowed="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-@:";
        const char *model=q->model;
        if (strlen(model)>1500 || model[strspn(model,c->cloudflare ?
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-@:/":allowed)] ||
            strstr(model,"..") || *model=='/' || !strcmp(model,".")) {
            free(wire);
            free(body);
            return cc_fail(c,CHACHA_CONFIG,"invalid model path");
        }
        if (c->gemini) {
            snprintf(native,sizeof(native),"/v1beta/models/%s:%s",model,c->count ? "countTokens":
                     q->on_stream ? "streamGenerateContent?alt=sse":"generateContent");
            auth="x-goog-api-key: ";
        } else snprintf(native,sizeof(native),"/accounts/%s/ai/run/%s",cl->account,model);
        endpoint=native;
    }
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
                     cl->key, *cl->key ? "\r\n" : "", (q->on_stream || (cl->subscription && !strcmp(cl->subscription,"codex"))) ? "text/event-stream" : "application/json", len);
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
    provider=canonical(provider);
    chacha_request effective=*req;
    if (!effective.model || !*effective.model) effective.model=cl->model;
    if (!strcmp(provider,"gemini") && !strncmp(effective.model,"models/",7)) effective.model+=7;
    if (!strcmp(provider,"cloudflare") && *effective.model=='/') effective.model++;
    if (!strcmp(provider,"bedrock") && *cl->model) effective.model=cl->model;
    req=&effective;
    chacha_client route = *cl;
    call c = {.client=&route, .req=req, .err=err, .deadline=deadline, .prefix=prefix, .provider=provider};
    c.responses = !strcmp(provider,"openai_resp") || !strcmp(provider,"sakana") || !strcmp(provider,"openai_codex");
    c.gemini=!strcmp(provider,"gemini");
    c.cloudflare=!strcmp(provider,"cloudflare");
    c.bedrock=!strcmp(provider,"bedrock");
    c.anthropic = !strcmp(provider,"anthropic") || !strcmp(provider,"minimax") || c.bedrock;
    if (models && (c.bedrock || !strcmp(provider,"azure"))) {
        cc_fail(&c,CHACHA_UNSUPPORTED,"model catalog unsupported");
        return NULL;
    }
    if (c.bedrock && (!*cl->region || !*cl->access || !*cl->secret)) {
        cc_fail(&c,CHACHA_CONFIG,"Bedrock region and AWS credentials required");
        return NULL;
    }
    if ((c.gemini || c.cloudflare) && (!*cl->key || (c.cloudflare && !*cl->account))) {
        cc_fail(&c,CHACHA_CONFIG,"missing API key or Cloudflare account");
        return NULL;
    }
    if (c.cloudflare && req->on_stream) {
        cc_fail(&c,CHACHA_UNSUPPORTED,"Cloudflare streaming unsupported");
        return NULL;
    }
    if (c.anthropic && !c.bedrock && !*cl->key) {
        cc_fail(&c,CHACHA_CONFIG,"Anthropic API key required");
        return NULL;
    }
    c.count = count;
    c.models = models;
    if (!strcmp(provider,"azure") && (!cl->custom_base || !*cl->deployment || !*cl->key)) {
        cc_fail(&c,CHACHA_CONFIG,"Azure requires endpoint, deployment and api key");
        return NULL;
    }
    char aws_host[160];
    snprintf(aws_host,sizeof(aws_host),"bedrock-runtime.%s.amazonaws.com",cl->region);
    if (!strcmp(provider,"jina") || !strcmp(provider,"typesafe") || !strcmp(provider,"doubao_speech")) {
        cc_fail(&c,CHACHA_UNSUPPORTED,"provider has no Chat route");
        return NULL;
    }
    bool known = false;
    for (size_t i=0; i<sizeof(routes)/sizeof(*routes); i++) {
        if (strcmp(provider, routes[i].name)) continue;
        known = true;
        if (!cl->custom_base) {
            route.host = c.bedrock ? aws_host:routes[i].host;
            route.path = c.bedrock ? "":routes[i].path;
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
    for (size_t i=0;i<c.pages;i++) free(c.cursors[i]);
    free(c.cursors);
    yyjson_mut_doc_free(c.blocks);
    free(c.frame.data);
    free(c.delta.data);
    free(c.signature.data);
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
    if (!cl) return false;
    if (!provider || !*provider) provider=cl->provider;
    return !strcmp(provider,"openai_resp") || !strcmp(provider,"anthropic") || !strcmp(provider,"gemini") ||
           !strcmp(provider,"bedrock") || !strcmp(provider,"openai_codex");
}

bool chacha_count_tokens(const chacha_client *cl, const chacha_request *req,
                         uint64_t *tokens, chacha_error *error) {
    chacha_error local;
    if (!error) error=&local;
    *error=(chacha_error){0};
    call c={.err=error};
    if (!cl || !tokens || !req || (req->options.stop_count && !req->options.stop) || (req->message_count && !req->messages) || (req->tool_count && !req->tools)) {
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
