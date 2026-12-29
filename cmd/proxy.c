#include "args.h"
#include "services.h"
#include <mbedtls/constant_time.h>
#include <chacha/subscription.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <errno.h>
#include <strings.h>
#include <time.h>

enum { CODEX,GROK,CLAUDE };
typedef struct {
    chacha_subscription sources[3];
    int single;
    const char *model;
    char backends[32];
    const char *bearer;
} router;

typedef struct {
    int fd;
    bool responses,image,started;
    const char *model;
    char id[64];
    long created;
} downstream;

static int send_text(int fd,const char *s) {
    size_t left=strlen(s);
    while (left) {
        ssize_t n=send(fd,s,left,MSG_NOSIGNAL);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return -1;
        s+=n;
        left-=n;
    }
    return 0;
}

static void json_reply(int fd,int status,const char *body) {
    char header[256];
    snprintf(header,sizeof(header),"HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",status,status==200 ? "OK":"Error",strlen(body));
    if (!send_text(fd,header)) send_text(fd,body);
}

static void failure(downstream *dst,int code) {
    const char *body=code>=500 ? "{\"error\":{\"message\":\"upstream request failed\",\"type\":\"upstream_error\"}}":
        "{\"error\":{\"message\":\"invalid or unsupported request\",\"type\":\"invalid_request_error\"}}";
    if (!dst->started) json_reply(dst->fd,code,body);
    else {
        send_text(dst->fd,"data: ");
        send_text(dst->fd,body);
        send_text(dst->fd,"\n\n");
    }
}

static int event_data(downstream *dst,const char *json) {
    if (!dst->started) {
        dst->started=true;
        if (send_text(dst->fd,"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
            "Connection: close\r\nCache-Control: no-store\r\nX-Accel-Buffering: no\r\n\r\n")) return -1;
    }
    return send_text(dst->fd,"data: ") || send_text(dst->fd,json) || send_text(dst->fd,"\n\n");
}

static void tool_json(D *doc,V *array,const chacha_tool_call *tool,bool stream) {
    V *item=yyjson_mut_arr_add_obj(doc,array);
    if (stream) yyjson_mut_obj_add_uint(doc,item,"index",tool->index);
    if (tool->id && *tool->id) yyjson_mut_obj_add_str(doc,item,"id",tool->id);
    yyjson_mut_obj_add_str(doc,item,"type","function");
    V *fn=yyjson_mut_obj_add_obj(doc,item,"function");
    if (tool->name && *tool->name) yyjson_mut_obj_add_str(doc,fn,"name",tool->name);
    if (tool->arguments) yyjson_mut_obj_add_str(doc,fn,"arguments",tool->arguments);
}

static char *chat_json(downstream *dst,const chacha_result *result,const chacha_event *event) {
    D *doc=yyjson_mut_doc_new(NULL);
    V *obj=yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc,obj,"id",dst->id);
    yyjson_mut_obj_add_str(doc,obj,"object",event ? "chat.completion.chunk":"chat.completion");
    yyjson_mut_obj_add_str(doc,obj,"model",dst->model);
    yyjson_mut_obj_add_int(doc,obj,"created",dst->created);
    V *choice=yyjson_mut_arr_add_obj(doc,yyjson_mut_obj_add_arr(doc,obj,"choices"));
    yyjson_mut_obj_add_uint(doc,choice,"index",0);
    V *msg=yyjson_mut_obj_add_obj(doc,choice,event ? "delta":"message");
    if (!dst->started) yyjson_mut_obj_add_str(doc,msg,"role","assistant");
    const char *text=event ? event->text:result->text;
    if (text) yyjson_mut_obj_add_str(doc,msg,"content",text);
    const char *reason=event ? event->reasoning_delta:result->choices[0].reasoning_content;
    if (reason) yyjson_mut_obj_add_str(doc,msg,"reasoning_content",reason);
    size_t count=event ? !!event->tool_delta:result->choices[0].tool_call_count;
    if (count) {
        V *array=yyjson_mut_obj_add_arr(doc,msg,"tool_calls");
        for (size_t i=0;i<count;i++) tool_json(doc,array,event ? event->tool_delta:result->choices[0].tool_calls+i,event!=NULL);
    }
    const char *finish=event ? event->finish_reason:result->finish_reason;
    if (finish) yyjson_mut_obj_add_str(doc,choice,"finish_reason",finish);
    else yyjson_mut_obj_add_null(doc,choice,"finish_reason");
    const chacha_usage *u=event ? &event->usage:&result->usage;
    if (u->present) {
        V *usage=yyjson_mut_obj_add_obj(doc,obj,"usage");
        yyjson_mut_obj_add_uint(doc,usage,"prompt_tokens",u->prompt_tokens);
        yyjson_mut_obj_add_uint(doc,usage,"completion_tokens",u->completion_tokens);
        yyjson_mut_obj_add_uint(doc,usage,"total_tokens",u->total_tokens);
    }
    char *json=yyjson_mut_val_write(obj,0,NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

static int forward(void *ctx,const chacha_event *e) {
    downstream *dst=ctx;
    if (dst->responses) return e->raw ? event_data(dst,e->raw):0;
    if (!e->done && !e->text_len && !e->reasoning_delta && !e->tool_delta) return 0;
    char *json=chat_json(dst,NULL,e);
    int rc=!json || event_data(dst,json);
    free(json);
    return rc;
}

static char *completed(chacha_result *r,bool image) {
    if (!r->raw_count) return NULL;
    const char *raw=r->raw[r->raw_count-1];
    yyjson_doc *doc=yyjson_read(raw,strlen(raw),0);
    J *root=yyjson_doc_get_root(doc),*response=GET(root,"response") ?: root;
    char *json=NULL;
    // Some streams carry the entire answer in deltas and end with empty output.
    if (!image && !yyjson_arr_size(GET(response,"output")) && r->choice_count) {
        D *d=yyjson_mut_doc_new(NULL);
        V *out=yyjson_val_mut_copy(d,response);
        yyjson_mut_obj_remove_key(out,"output");
        V *items=yyjson_mut_obj_add_arr(d,out,"output");
        if (r->text_len) {
            V *msg=yyjson_mut_arr_add_obj(d,items);
            yyjson_mut_obj_add_str(d,msg,"type","message");
            yyjson_mut_obj_add_str(d,msg,"role","assistant");
            V *part=yyjson_mut_arr_add_obj(d,yyjson_mut_obj_add_arr(d,msg,"content"));
            yyjson_mut_obj_add_str(d,part,"type","output_text");
            yyjson_mut_obj_add_str(d,part,"text",r->text);
        }
        for (size_t i=0;i<r->choices[0].tool_call_count;i++) {
            chacha_tool_call *fn=r->choices[0].tool_calls+i;
            V *item=yyjson_mut_arr_add_obj(d,items);
            yyjson_mut_obj_add_str(d,item,"type","function_call");
            yyjson_mut_obj_add_str(d,item,"call_id",fn->id ?: "");
            yyjson_mut_obj_add_str(d,item,"name",fn->name ?: "");
            yyjson_mut_obj_add_str(d,item,"arguments",fn->arguments ?: "");
        }
        json=yyjson_mut_val_write(out,0,NULL);
        yyjson_mut_doc_free(d);
    } else if (!image) json=yyjson_val_write(response,0,NULL);
    else {
        D *d=yyjson_mut_doc_new(NULL);
        V *out=yyjson_mut_obj(d),*data=yyjson_mut_obj_add_arr(d,out,"data");
        yyjson_mut_obj_add_uint(d,out,"created",NUM(response,"created_at") ?: (uint64_t)time(NULL));
        size_t i,n;
        J *v;
        EACH(GET(response,"output")) {
            if (!EQ(STR(v,"type"),"image_generation_call") || !*STR(v,"result")) continue;
            V *asset=yyjson_mut_arr_add_obj(d,data);
            yyjson_mut_obj_add_str(d,asset,"b64_json",STR(v,"result"));
            if (*STR(v,"revised_prompt")) yyjson_mut_obj_add_str(d,asset,"revised_prompt",STR(v,"revised_prompt"));
        }
        if (yyjson_mut_arr_size(data)) json=yyjson_mut_val_write(out,0,NULL);
        yyjson_mut_doc_free(d);
    }
    yyjson_doc_free(doc);
    return json;
}

static bool messages(D *doc,J *body,chacha_request *q) {
    J *items=GET(body,"messages"),*tools=GET(body,"tools");
    if (!yyjson_arr_size(items) || yyjson_arr_size(items)>4096 || yyjson_arr_size(tools)>128 ||
        (tools && !yyjson_is_arr(tools)) || GET(body,"seed") || yyjson_is_true(GET(body,"logprobs")) ||
        (GET(body,"n") && NUM(body,"n")!=1)) return false;
    q->message_count=yyjson_arr_size(items);
    chacha_message *msgs=calloc(q->message_count,sizeof(*msgs));
    q->messages=msgs;
    if (!msgs) return false;
    size_t i,n;
    J *v;
    EACH(items) {
        chacha_message *m=msgs+i;
        m->role=STR(v,"role");
        if (EQ(m->role,"developer")) m->role="system";
        m->content=STR(v,"content");
        if (GET(v,"tool_call_id")) m->tool_call_id=STR(v,"tool_call_id");
        J *content=GET(v,"content");
        if (yyjson_is_arr(content)) {
            size_t j,count;
            J *part;
            yyjson_arr_foreach(content,j,count,part) {
                if (EQ(STR(part,"type"),"text") && !*m->content) m->content=STR(part,"text");
                else if (EQ(STR(part,"type"),"image_url") && !m->image_url) m->image_url=STR(GET(part,"image_url"),"url");
                else return false;
            }
        } else if (content && !yyjson_is_str(content) && !yyjson_is_null(content)) return false;
        J *calls=GET(v,"tool_calls");
        if (yyjson_arr_size(calls)) {
            size_t j,count;
            J *item;
            if (yyjson_arr_size(calls)>128) return false;
            chacha_tool_call *parts=calloc(yyjson_arr_size(calls),sizeof(*parts));
            if (!parts) return false;
            m->tool_calls=parts;
            m->tool_call_count=yyjson_arr_size(calls);
            yyjson_arr_foreach(calls,j,count,item) {
                J *fn=GET(item,"function");
                parts[j]=(chacha_tool_call){.index=j,.id=STR(item,"id"),.name=STR(fn,"name"),.arguments=STR(fn,"arguments")};
            }
        }
    }
    if (yyjson_arr_size(tools)) {
        chacha_tool *t=calloc(yyjson_arr_size(tools),sizeof(*t));
        if (!t) return false;
        q->tools=t;
        q->tool_count=yyjson_arr_size(tools);
        EACH(tools) {
            J *fn=GET(v,"function");
            if (!EQ(STR(v,"type"),"function") || !*STR(fn,"name")) return false;
            t[i].name=STR(fn,"name");
            t[i].description=STR(fn,"description");
            if (GET(fn,"parameters")) t[i].parameters_json=yyjson_val_write(GET(fn,"parameters"),0,NULL);
        }
    }
    J *choice=GET(body,"tool_choice");
    if (choice) q->tool_choice=yyjson_is_str(choice) ? yyjson_get_str(choice):STR(GET(choice,"function"),"name");
    if (GET(body,"reasoning_effort")) q->options.reasoning_effort=STR(body,"reasoning_effort");
    V *raw=yyjson_mut_obj(doc);
    const char *fields[]={"response_format","parallel_tool_calls","metadata","service_tier","user","store"};
    for (i=0;i<sizeof(fields)/sizeof(*fields);i++) if (GET(body,fields[i]))
        yyjson_mut_obj_add_val(doc,raw,fields[i],yyjson_val_mut_copy(doc,GET(body,fields[i])));
    if (yyjson_mut_obj_size(raw)) q->options.raw_json=yyjson_mut_val_write(raw,0,NULL);
    return true;
}

static char *raw_input(D *doc,J *body,bool image) {
    V *raw=yyjson_mut_obj(doc);
    if (!image) {
        raw=yyjson_val_mut_copy(doc,body);
        yyjson_mut_obj_remove_key(raw,"stream");
        yyjson_mut_obj_remove_key(raw,"model");
        yyjson_mut_obj_remove_key(raw,"max_output_tokens");
        yyjson_mut_obj_remove_key(raw,"temperature");
        yyjson_mut_obj_remove_key(raw,"top_p");
    } else {
        if (!*STR(body,"prompt") || !*STR(body,"model") || (GET(body,"n") && NUM(body,"n")!=1) ||
            *STR(body,"user") || (*STR(body,"response_format") && !EQ(STR(body,"response_format"),"b64_json"))) return NULL;
        yyjson_mut_obj_add_str(doc,raw,"input",STR(body,"prompt"));
        V *tool=yyjson_mut_arr_add_obj(doc,yyjson_mut_obj_add_arr(doc,raw,"tools"));
        yyjson_mut_obj_add_str(doc,tool,"type","image_generation");
        yyjson_mut_obj_add_str(doc,tool,"action","generate");
        const char *keys[]={"model","size","quality","background","output_format","output_compression","moderation"};
        for (size_t i=0;i<sizeof(keys)/sizeof(*keys);i++) if (GET(body,keys[i]))
            yyjson_mut_obj_add_val(doc,tool,keys[i],yyjson_val_mut_copy(doc,GET(body,keys[i])));
    }
    return yyjson_mut_val_write(raw,0,NULL);
}

static void dispatch(router *routes,downstream *dst,J *body) {
    bool stream=yyjson_is_true(GET(body,"stream"));
    const char *model=STR(body,"model");
    if (!*model || dst->image) model=routes->model;
    int backend=routes->single;
    if (backend<0) backend=!strncasecmp(model,"grok-",5) ? GROK:!strncasecmp(model,"claude-",7) ? CLAUDE:CODEX;
    if (dst->image) backend=CODEX;
    chacha_subscription cfg=routes->sources[backend];
    if (!cfg.token_file || !*model || (dst->responses && backend==CLAUDE) || (dst->image && stream) ||
        (GET(body,"stream") && !yyjson_is_bool(GET(body,"stream"))) || (backend==CLAUDE && GET(body,"response_format"))) {
        failure(dst,400);
        return;
    }
    dst->model=model;
    cfg.cancel_fd=&dst->fd;
    D *d=yyjson_mut_doc_new(NULL);
    chacha_request q={.model=model,.on_stream=stream ? forward:NULL,.context=dst,.cancel_fd=&dst->fd};
    q.options.reasoning_details=true;
    int error=400;
    if (dst->responses || dst->image) {
        q.options.raw_json=raw_input(d,body,dst->image);
        if (!q.options.raw_json) goto done;
    } else if (!messages(d,body,&q)) goto done;
    J *max=GET(body,"max_output_tokens") ?: GET(body,"max_completion_tokens") ?: GET(body,"max_tokens");
    int tokens=yyjson_get_int(max);
    if (max && (tokens<=0 || !yyjson_is_uint(max) || yyjson_get_uint(max)>INT_MAX)) goto done;
    if (max) q.options.max_tokens=&tokens;
    double temperature=yyjson_get_num(GET(body,"temperature")),top=yyjson_get_num(GET(body,"top_p"));
    if (GET(body,"temperature")) q.options.temperature=&temperature;
    if (GET(body,"top_p")) q.options.top_p=&top;
    chacha_error err;
    chacha_result *r=chacha_subscription_chat(&cfg,&q,&err);
    if (!r) {
        error=err.code==CHACHA_CANCELLED || err.code==CHACHA_CALLBACK ? 0:
            err.code==CHACHA_TIMEOUT ? 504:err.code==CHACHA_CONFIG || err.code==CHACHA_UNSUPPORTED ? 400:502;
        goto done;
    }
    error=0;
    if (stream) event_data(dst,"[DONE]");
    else {
        char *json=dst->responses || dst->image ? completed(r,dst->image):r->choice_count ? chat_json(dst,r,NULL):NULL;
        if (json) json_reply(dst->fd,200,json);
        else error=502;
        free(json);
    }
    chacha_result_free(r);
done:
    if (error) failure(dst,error);
    if (q.messages) for (size_t i=0;i<q.message_count;i++) free((void *)q.messages[i].tool_calls);
    for (size_t i=0;i<q.tool_count;i++) free((void *)q.tools[i].parameters_json);
    free((void *)q.messages);
    free((void *)q.tools);
    free((void *)q.options.raw_json);
    yyjson_mut_doc_free(d);
}

// Exactly one request per connection. Once the body is consumed the socket
// doubles as a cancellation fd for DNS, TLS, refresh and response waits.
static void handle(router *routes,int fd) {
    downstream dst={.fd=fd,.created=time(NULL)};
    snprintf(dst.id,sizeof(dst.id),"chatcmpl-%ld-%d",dst.created,(int)getpid());
    char head[32768];
    size_t used=0;
    char *split=NULL;
    while (!split && used<sizeof(head)-1) {
        ssize_t n=recv(fd,head+used,sizeof(head)-1-used,0);
        if (n<=0) return;
        used+=n;
        head[used]=0;
        split=strstr(head,"\r\n\r\n");
    }
    if (!split || memchr(head,0,split-head)) goto bad;
    size_t offset=split+4-head;
    split[2]=0;
    char *p=strstr(head,"\r\n");
    *p=0;
    if (EQ(head,"GET /healthz HTTP/1.1")) {
        char json[128];
        snprintf(json,sizeof(json),"{\"status\":\"ok\",\"backend\":\"%s\"}",routes->backends);
        json_reply(fd,200,json);
        return;
    }
    dst.responses=EQ(head,"POST /v1/responses HTTP/1.1");
    dst.image=EQ(head,"POST /v1/images/generations HTTP/1.1");
    if (!dst.responses && !dst.image && !EQ(head,"POST /v1/chat/completions HTTP/1.1")) {
        failure(&dst,404);
        return;
    }
    size_t size=0;
    const char *auth=NULL;
    for (p+=2;*p;) {
        char *end=strstr(p,"\r\n");
        if (!end) goto bad;
        *end=0;
        char *val=strchr(p,':');
        if (!val || val==p || strcspn(p," \t")<(size_t)(val-p)) goto bad;
        *val++=0;
        val+=strspn(val," \t");
        if (!strcasecmp(p,"Transfer-Encoding") || !strcasecmp(p,"Origin")) goto bad;
        if (!strcasecmp(p,"Authorization")) {
            if (auth) goto bad;
            auth=val;
        }
        if (!strcasecmp(p,"Content-Length")) {
            if (size || !*val || val[strspn(val,"0123456789")]) goto bad;
            size=strtoul(val,NULL,10);
            if (!size || size>32*1024*1024) goto bad;
        }
        p=end+2;
    }
    if (routes->bearer && (!auth || strncasecmp(auth,"Bearer ",7) || strlen(auth+7)!=strlen(routes->bearer) ||
        mbedtls_ct_memcmp(auth+7,routes->bearer,strlen(routes->bearer)))) {
        json_reply(fd,401,"{\"error\":{\"message\":\"unauthorized\"}}");
        return;
    }
    if (!size || used-offset>size) goto bad;
    char *data=malloc(size);
    if (!data) goto bad;
    size_t got=used-offset;
    memcpy(data,head+offset,got);
    while (got<size) {
        ssize_t n=recv(fd,data+got,size-got,0);
        if (n<=0) { free(data); return; }
        got+=n;
    }
    yyjson_doc *doc=yyjson_read(data,size,0);
    free(data);
    J *body=yyjson_doc_get_root(doc);
    if (yyjson_is_obj(body) && svc_unique(body,0)) dispatch(routes,&dst,body);
    else failure(&dst,400);
    yyjson_doc_free(doc);
    return;
bad:
    failure(&dst,400);
}

int serve(arguments a,chacha_subscription cfg) {
    router routes={.single=-1,.model=option(a,"model","")};
    routes.bearer=getenv("CHACHA_PROXY_TOKEN");
    if (routes.bearer && !*routes.bearer) return 2;
    const char *names[]={"codex","grok","claude"};
    const char *ids[]={"codex-client-id","grok-client-id","claude-client-id"};
    const char *files[]={"codex-token-file","grok-token-file","claude-token-file"};
    if (cfg.backend && EQ(cfg.backend,"xai")) cfg.backend="grok";
    if (!!cfg.backend!=!!cfg.token_file) return 2;
    for (int i=0;i<3;i++) {
        const char *file=option(a,files[i],NULL);
        if (cfg.backend) {
            if (file) return 2;
            if (!EQ(cfg.backend,names[i])) continue;
            routes.single=i;
            file=cfg.token_file;
        }
        if (!file) continue;
        for (int j=0;j<i;j++) if (routes.sources[j].token_file && EQ(routes.sources[j].token_file,file)) return 2;
        routes.sources[i]=cfg;
        routes.sources[i].backend=names[i];
        routes.sources[i].token_file=file;
        routes.sources[i].client_id=option(a,ids[i],cfg.client_id);
        if (i==CLAUDE) routes.sources[i].claude_version=option(a,"claude-code-version",NULL);
        if (*routes.backends) strcat(routes.backends,",");
        strcat(routes.backends,names[i]);
    }
    if (!*routes.backends) return 2;
    const char *listen_addr=option(a,"listen","127.0.0.1:8080");
    unsigned port;
    char extra;
    if (sscanf(listen_addr,"127.0.0.1:%5u%c",&port,&extra)!=1 || port>65535) return 2;
    const char *refresh=option(a,"refresh-interval","30s");
    char *suffix;
    long interval=strtol(refresh,&suffix,10);
    if (interval<0 || interval>86400 || (*suffix && !EQ(suffix,"s"))) return 2;
    int server=socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK),.sin_port=htons(port)};
    socklen_t len=sizeof(addr);
    if (server<0 || bind(server,(struct sockaddr *)&addr,len) || listen(server,64) ||
        getsockname(server,(struct sockaddr *)&addr,&len)) {
        perror("listen");
        if (server>=0) close(server);
        return 1;
    }
    printf("listening 127.0.0.1:%u\n",(unsigned)ntohs(addr.sin_port));
    fflush(stdout);
    int active=0;
    long next=cc_now()+interval*1000;
    for (;;) {
        while (waitpid(-1,NULL,WNOHANG)>0) active--;
        if (active>=32) {
            if (waitpid(-1,NULL,0)>0) active--;
            continue;
        }
        bool renew=interval && cc_now()>=next;
        int fd=-1;
        if (!renew) {
            struct pollfd p={server,POLLIN,0};
            int rc=poll(&p,1,500);
            if (!rc || (rc<0 && errno==EINTR)) continue;
            if (rc<0) break;
            fd=accept(server,NULL,NULL);
            if (fd<0) continue;
        } else next=cc_now()+interval*1000;
        pid_t pid=fork();
        if (!pid) {
            close(server);
            if (renew) {
                for (int i=0;i<3;i++) if (routes.sources[i].token_file)
                    chacha_refresh(routes.sources+i,false,NULL);
            } else {
                struct timeval timeout={.tv_sec=10};
                setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
                setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
                alarm(30+(cfg.timeout_ms ?: 60000)/1000);
                handle(&routes,fd);
                close(fd);
            }
            _exit(0);
        }
        if (pid>0) active++;
        if (fd>=0) close(fd);
    }
    close(server);
    return 1;
}
