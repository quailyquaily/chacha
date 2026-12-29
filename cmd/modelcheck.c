#include "args.h"
#include "config.h"
#include "services.h"
#include <sys/wait.h>
#include <unistd.h>
#include <strings.h>

static const char *cases[]={"text","json","cache","tool","pricing"};
static const char *only,*output;
static bool selected[5],list;
static int parallel;

typedef struct {
    int status,requests,http;
    long ms;
    uint64_t tokens,cached;
    double cost;
    char currency[8];
} result;

static bool matches(const char *name) {
    if (!only || !*only) return true;
    for (const char *p=only;*p;) {
        size_t n=strcspn(p,",");
        if (n) for (const char *s=name;*s;s++) if (!strncasecmp(s,p,n)) return true;
        p+=n;
        if (*p) p++;
    }
    return false;
}

static bool valid(chacha_result *r,int k) {
    if (k==0) return r->text && strstr(r->text,"modelcheck-ok");
    if (k==2) return r->usage.cached_tokens>0;
    if (k==4) return r->usage.currency!=NULL;
    const char *text=r->text;
    if (k==3) {
        if (!r->choice_count || r->choices[0].tool_call_count!=1) return false;
        chacha_tool_call *fn=r->choices[0].tool_calls;
        if (!fn->name || !EQ(fn->name,"get_weather")) return false;
        text=fn->arguments;
    }
    const char *start=text ? strchr(text,'{'):NULL,*end=text ? strrchr(text,'}'):NULL;
    if (!start || !end || end<start) return false;
    yyjson_doc *doc=yyjson_read(start,end-start+1,0);
    J *obj=yyjson_doc_get_root(doc);
    bool ok=!strcasecmp(STR(obj,"city"),"Tokyo") && (k==3 ||
        (EQ(STR(obj,"country"),"Japan") && yyjson_is_num(GET(obj,"population_millions"))));
    yyjson_doc_free(doc);
    return ok;
}

static void check_model(const stream_case *t,result *rows) {
    const char *key=getenv(t->key_ref);
    if (!key || !*key || (t->requires_base && !t->base)) return;
    chacha_config cfg={.provider=t->provider,.model=t->model,.api_key=key,.base_url=t->base,.timeout_ms=t->timeout*1000};
    chacha_error err;
    chacha_client *cl=chacha_client_new(&cfg,&err);
    bool priced=true,observed=false;
    const char *cache=t->cache_breakpoint ?: "auto";
    bool breakpoint=EQ(cache,"on") || (EQ(cache,"auto") && EQ(t->provider,"anthropic"));
    const char *mode=t->json_mode ?: "auto";
    char prefix[24000];
    int len=snprintf(prefix,sizeof(prefix),"cache check %ld\n",cc_now());
    while (len<23000) len+=snprintf(prefix+len,sizeof(prefix)-len,"Reference line %d for a repeated prefix. ",len);
    strcpy(prefix+len,"\nReply with exactly: cache-ok");
    const char *prompts[]={"Reply with exactly this text and nothing else: modelcheck-ok",
        "Return only a JSON object with city Tokyo, country Japan, and a numeric population_millions.",
        prefix,"Call get_weather with city Tokyo.","Reply with exactly: modelcheck-ok"};
    for (int k=0;k<5;k++) if (selected[k]) {
        result *row=rows+k;
        row->status=-1;
        if (k==4 && observed) { row->status=priced ? 1:-1; continue; }
        chacha_message msg={.role="user",.content=prompts[k],.cache_breakpoint=k==2 && breakpoint};
        chacha_tool tool={.name="get_weather",.description="Get city weather",
            .parameters_json="{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}},\"required\":[\"city\"]}"};
        chacha_request req={.messages=&msg,.message_count=1,.options={.reasoning_effort=t->effort,.inference_provider=t->inference_provider}};
        if (t->max_tokens) req.options.max_tokens=&t->max_tokens;
        if (t->has_budget) req.options.reasoning_budget=&t->budget;
        if (k==3) { req.tools=&tool; req.tool_count=1; }
        if (k==1 && !EQ(mode,"prompt") && EQ(t->provider,"gemini"))
            req.options.raw_json="{\"response_mime_type\":\"application/json\"}";
        else if (k==1 && !EQ(mode,"prompt") && (EQ(mode,"native") || EQ(t->provider,"openai") || EQ(t->provider,"openai_resp")))
            req.options.raw_json="{\"response_format\":{\"type\":\"json_object\"}}";
        long start=cc_now();
        for (int j=0;cl && j<=(k==2 ? t->attempts:0);j++) {
            chacha_result *r=chacha_chat(cl,&req,&err);
            row->http=err.http_status;
            row->requests++;
            if (!r) break;
            observed=true;
            if (!r->usage.currency) priced=false;
            else {
                row->cost+=r->usage.cost;
                snprintf(row->currency,sizeof(row->currency),"%s",r->usage.currency);
            }
            row->tokens+=r->usage.total_tokens;
            row->cached=r->usage.cached_tokens;
            bool ok=(k!=2 || j>0) && valid(r,k);
            chacha_result_free(r);
            if (ok) { row->status=1; break; }
        }
        row->ms=cc_now()-start;
    }
    chacha_client_free(cl);
}

static int run(const stream_case *models,size_t n) {
    D *doc=yyjson_mut_doc_new(NULL);
    V *report=yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc,report);
    int rc=0,found=0;
    for (size_t i=0;i<n;) {
        int pipes[32],count=0;
        pid_t ids[32];
        size_t indexes[32];
        while (i<n && count<parallel) {
            const stream_case *t=models+i;
            size_t index=i++;
            char name[768];
            snprintf(name,sizeof(name),"%s/%s",t->name,t->model);
            if (!matches(name)) continue;
            found++;
            if (list) {
                const char *key=getenv(t->key_ref);
                printf("%s %s\n",name,t->requires_base && !t->base ? "missing-base":key && *key ? "ready":"missing-key");
                continue;
            }
            int fds[2];
            if (pipe(fds)) { rc=1; break; }
            pid_t pid=fork();
            if (!pid) {
                close(fds[0]);
                result rows[5]={0};
                check_model(t,rows);
                _exit(write(fds[1],rows,sizeof(rows))==sizeof(rows) ? 0:1);
            }
            close(fds[1]);
            if (pid<0) { close(fds[0]); rc=1; break; }
            pipes[count]=fds[0];
            ids[count]=pid;
            indexes[count++]=index;
        }
        for (int j=0;j<count;j++) {
            const stream_case *t=models+indexes[j];
            result rows[5]={0};
            ssize_t len=read(pipes[j],rows,sizeof(rows));
            close(pipes[j]);
            int status;
            if (waitpid(ids[j],&status,0)<0 || status || len!=sizeof(rows)) { rc=1; continue; }
            for (int k=0;k<5;k++) if (selected[k]) {
                result *r=rows+k;
                const char *state=r->status>0 ? "PASS":r->status<0 ? "FAIL":"SKIP";
                if (r->status<0) rc=1;
                printf("%s/%s %s %s %ldms requests=%d http=%d cached=%llu\n",t->name,t->model,
                    cases[k],state,r->ms,r->requests,r->http,(unsigned long long)r->cached);
                V *obj=yyjson_mut_arr_add_obj(doc,report);
                yyjson_mut_obj_add_str(doc,obj,"provider",t->name);
                yyjson_mut_obj_add_str(doc,obj,"model",t->model);
                yyjson_mut_obj_add_str(doc,obj,"case",cases[k]);
                yyjson_mut_obj_add_str(doc,obj,"status",state);
                yyjson_mut_obj_add_int(doc,obj,"requests",r->requests);
                yyjson_mut_obj_add_int(doc,obj,"duration_ms",r->ms);
                yyjson_mut_obj_add_uint(doc,obj,"tokens",r->tokens);
                yyjson_mut_obj_add_uint(doc,obj,"cached_tokens",r->cached);
                if (*r->currency) {
                    yyjson_mut_obj_add_strcpy(doc,obj,"currency",r->currency);
                    yyjson_mut_obj_add_real(doc,obj,"cost",r->cost);
                }
            }
        }
    }
    if (!found) rc=2;
    if (output && !list) {
        FILE *f=fopen(output,"wx");
        char *json=yyjson_mut_write(doc,0,NULL);
        if (!f || !json || fputs(json,f)<0) rc=1;
        if (f && fclose(f)) rc=1;
        free(json);
    }
    yyjson_mut_doc_free(doc);
    return rc;
}

int main(int argc,char **argv) {
    arguments a={argc,argv};
    if (flag(a,"help")) {
        puts("modelcheck [--config FILE] [--only SUBSTR,...] [--cases text,json,cache,tool,pricing] [--parallel N] [--json FILE] [--list]");
        return 0;
    }
    if (!valid_options(a,1,argc,
        "config= only= json= list parallel= cases=")) return 2;
    only=option(a,"only",NULL);
    output=option(a,"json",NULL);
    list=flag(a,"list");
    parallel=number(a,"parallel",4);
    if (!parallel || parallel>32) return 2;
    char *names=strdup(option(a,"cases","text,json,cache,tool,pricing"));
    for (char *p=strtok(names,",");p;p=strtok(NULL,",")) {
        int k=0;
        while (k<5 && !EQ(cases[k],p)) k++;
        if (k==5) { free(names); return 2; }
        selected[k]=true;
    }
    free(names);
    return model_config(option(a,"config","../uniai/cmd/modelcheck/config.example.yaml"),run);
}
