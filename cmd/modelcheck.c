#include "args.h"
#include "config.h"
#include "services.h"
#include <sys/wait.h>
#include <sys/mman.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#include <strings.h>

static const char *cases[]={"text","json","cache","tool","pricing"};
static const char *only,*output;
static bool list,color,verbose;
static int parallel,order[5],columns[5],count;

typedef struct {
    int status,requests;
    long ms;
    chacha_usage usage,cold;
    bool rate;
    double cost;
    char currency[8],detail[384],response[304];
} result;

typedef struct {
    const stream_case *cfg;
    char name[620],skip[256],price[160];
    const char *price_color;
    result rows[5];
} model;

static const char *symbol(const char *currency) {
    return EQ(currency,"CNY") ? "¥":"$";
}

static void describe(model *m,const stream_case *t) {
    m->cfg=t;
    const char *key=getenv(t->key_ref);
    const char *missing=(!key || !*key) ? (t->key_options ?: t->key_ref):t->base_ref;
    if (missing) snprintf(m->skip,sizeof(m->skip),"env %s is empty",missing);
    const char *provider=t->inference_provider;
    if (!provider) {
        if (t->base && strstr(t->base,"minimax.cn")) provider="minimax_cn";
        else if (EQ(t->provider,"ark") || EQ(t->provider,"doubao")) provider="ark";
        else if (EQ(t->provider,"minimax") || EQ(t->provider,"deepseek_cn")) provider=t->provider;
    }
    chacha_usage in={.prompt_tokens=1000},out={.completion_tokens=1000},
        cached={.prompt_tokens=1000,.cached_tokens=1000};
    if (!chacha_estimate(provider,t->model,&in) || !chacha_estimate(provider,t->model,&out)) {
        strcpy(m->price,"unpriced");
        m->price_color="31";
        return;
    }
    const char *sym=symbol(in.currency);
    char cache[64]="no cached rate";
    if (chacha_estimate(provider,t->model,&cached))
        snprintf(cache,sizeof(cache),"%s%.4g cached",sym,cached.cost*1000);
    else m->price_color="33";
    snprintf(m->price,sizeof(m->price),"%s%.4g in / %s / %s%.4g out per 1M",sym,in.cost*1000,cache,sym,out.cost*1000);
}

static void excerpt(char *out,const char *text) {
    size_t n=0;
    bool space=false;
    for (const unsigned char *p=(const unsigned char *)text;p && *p;p++) {
        if (isspace(*p)) { space=n>0; continue; }
        if (n+space>=300) {
            if ((*p&192)==128) {
                while (n && (out[n-1]&192)==128) n--;
                if (n) n--;
            }
            strcpy(out+n,"...");
            return;
        }
        if (space) out[n++]=' ';
        space=false;
        out[n++]=*p;
    }
    out[n]=0;
}

static bool matches(const char *name,const char *id) {
    if (!only || !*only) return true;
    for (const char *p=only;*p;) {
        size_t n=strcspn(p,",");
        const char *end=p+n;
        while (p<end && isspace((unsigned char)*p)) p++;
        n=end-p;
        while (n && isspace((unsigned char)p[n-1])) n--;
        if (n) {
            for (const char *s=name;*s;s++) if (!strncmp(s,p,n)) return true;
            for (const char *s=id;*s;s++) if (!strncmp(s,p,n)) return true;
        }
        p=end+(*end!=0);
    }
    return false;
}

static bool valid(chacha_result *r,int k,result *row) {
    if (k==0) return r->text && strstr(r->text,"modelcheck-ok");
    if (k==2) return r->usage.cached_tokens>0;
    if (k==4) return r->usage.currency!=NULL;
    if (k==3) {
        if (!r->choice_count || !r->choices[0].tool_call_count) {
            strcpy(row->detail,"no tool call returned");
            return false;
        }
        chacha_tool_call *calls=r->choices[0].tool_calls;
        for (size_t i=0;i<r->choices[0].tool_call_count;i++) {
            if (!calls[i].name || !EQ(calls[i].name,"get_weather")) continue;
            const char *args=calls[i].arguments ?: "";
            yyjson_doc *doc=yyjson_read(args,strlen(args),0);
            const char *city=STR(yyjson_doc_get_root(doc),"city");
            bool found=false;
            for (const char *p=city;*p;p++) if (!strncasecmp(p,"Tokyo",5)) found=true;
            if (!doc) snprintf(row->detail,sizeof(row->detail),"get_weather arguments are not JSON: \"%.300s\"",args);
            else if (!found) snprintf(row->detail,sizeof(row->detail),"get_weather city = \"%.300s\", want Tokyo",city);
            yyjson_doc_free(doc);
            return found;
        }
        snprintf(row->detail,sizeof(row->detail),"no get_weather call (got %.300s)",calls[0].name ?: "");
        return false;
    }
    const char *text=r->text ?: "";
    const char *start=strchr(text,'{'),*end=strrchr(text,'}');
    if (!start || !end || end<start) {
        strcpy(row->detail,"no JSON object in reply");
        return false;
    }
    yyjson_doc *doc=yyjson_read(start,end-start+1,0);
    J *obj=yyjson_doc_get_root(doc);
    const char *city=STR(obj,"city"),*country=STR(obj,"country");
    if (!doc) strcpy(row->detail,"invalid JSON");
    else if (strcasecmp(city,"Tokyo")) snprintf(row->detail,sizeof(row->detail),"city = %.280s, want Tokyo",*city ? city:"<nil>");
    else if (strcasecmp(country,"Japan")) snprintf(row->detail,sizeof(row->detail),"country = %.280s, want Japan",*country ? country:"<nil>");
    else if (!yyjson_is_num(GET(obj,"population_millions")))
        snprintf(row->detail,sizeof(row->detail),"population_millions = %.280s, want a number",yyjson_get_str(GET(obj,"population_millions")) ?: "<nil>");
    yyjson_doc_free(doc);
    return !*row->detail;
}

static double hit_rate(const result *r) {
    return r->usage.prompt_tokens ? (double)r->usage.cached_tokens/r->usage.prompt_tokens:0;
}

static void check_model(model *m) {
    const stream_case *t=m->cfg;
    const char *key=getenv(t->key_ref);
    chacha_config cfg={.provider=t->provider,.model=t->model,.api_key=key,.base_url=t->base,.timeout_ms=t->timeout*1000};
    chacha_error err;
    chacha_client *cl=chacha_client_new(&cfg,&err);
    bool priced=true;
    int observed=0;
    const char *cache=t->cache_breakpoint ?: "auto";
    bool anthropic=EQ(t->provider,"anthropic");
    bool breakpoint=EQ(cache,"on") || (EQ(cache,"auto") && anthropic);
    const char *mode=t->json_mode ?: "auto";
    char prefix[24000];
    int len=snprintf(prefix,sizeof(prefix),"cache check %ld\n",cc_now());
    while (len<23000) len+=snprintf(prefix+len,sizeof(prefix)-len,"Reference line %d for a repeated prefix. ",len);
    strcpy(prefix+len,"\nReply with exactly: cache-ok");
    const char *prompts[]={"Reply with exactly this text and nothing else: modelcheck-ok",
        "Return only a JSON object with city Tokyo, country Japan, and a numeric population_millions.",
        prefix,"Call get_weather with city Tokyo.","Reply with exactly: modelcheck-ok"};
    bool prompt=EQ(mode,"prompt") || (EQ(mode,"auto") && (EQ(t->provider,"anthropic") || EQ(t->provider,"minimax")));
    for (int i=0;i<count;i++) {
        int k=order[i];
        result *row=m->rows+k;
        row->status=-1;
        chacha_message msg={.role="user",.content=prompts[k],.cache_breakpoint=k==2 && breakpoint};
        if (msg.cache_breakpoint && anthropic) msg.cache_ttl="5m";
        chacha_tool tool={.name="get_weather",.description="Get city weather",
            .parameters_json="{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}},\"required\":[\"city\"]}"};
        chacha_request req={.messages=&msg,.message_count=1,.options={.reasoning_effort=t->effort,.inference_provider=t->inference_provider}};
        if (t->max_tokens) req.options.max_tokens=&t->max_tokens;
        if (t->has_budget) req.options.reasoning_budget=&t->budget;
        if (k==3) { req.tools=&tool; req.tool_count=1; }
        if (k==1 && !prompt && EQ(t->provider,"gemini"))
            req.options.raw_json="{\"response_mime_type\":\"application/json\"}";
        else if (k==1 && !prompt)
            req.options.raw_json="{\"response_format\":{\"type\":\"json_object\"}}";
        long start=cc_now();
        int before=observed;
        for (int j=0;cl && !(k==4 && before) && j<=(k==2 ? t->attempts:0);j++) {
            chacha_result *r=chacha_chat(cl,&req,&err);
            row->requests++;
            if (!r) break;
            observed++;
            if (!r->usage.currency) priced=false;
            else {
                row->cost+=r->usage.cost;
                snprintf(row->currency,sizeof(row->currency),"%s",r->usage.currency);
            }
            if (k==2 && !j) row->cold=r->usage;
            else {
                row->usage=r->usage;
                row->rate=k==2;
                if (k!=4) excerpt(row->response,r->text);
            }
            bool ok=(k!=2 || j>0) && valid(r,k,row);
            chacha_result_free(r);
            if (ok) { row->status=1; break; }
        }
        if (!cl || (row->requests && observed-before!=row->requests)) {
            if (err.http_status) snprintf(row->detail,sizeof(row->detail),"HTTP %d",err.http_status);
            else snprintf(row->detail,sizeof(row->detail),"%s",err.message);
        } else if (k==4) {
            if (EQ(m->price,"unpriced")) snprintf(row->detail,sizeof(row->detail),"no catalog price for \"%.320s\"",t->model);
            else if (!priced) strcpy(row->detail,"responses without cost");
            else {
                row->status=1;
                snprintf(row->detail,sizeof(row->detail),"%s; %d responses costed",m->price,observed);
            }
            if (!priced || EQ(m->price,"unpriced")) row->status=-1;
        } else if (k==2) {
            char note[100]="";
            if (row->cold.cache_write_tokens) snprintf(note,sizeof(note),"; cold request wrote %llu",
                (unsigned long long)row->cold.cache_write_tokens);
            const char *kind=!breakpoint ? " [implicit]":anthropic ? " [breakpoint ttl=5m]":" [breakpoint]";
            if (row->status>0) snprintf(row->detail,sizeof(row->detail),
                "hit rate %.1f%% on repeat %d: cached %llu of %llu input tokens%s%s",100*hit_rate(row),
                row->requests-1,(unsigned long long)row->usage.cached_tokens,(unsigned long long)row->usage.prompt_tokens,note,kind);
            else snprintf(row->detail,sizeof(row->detail),"hit rate 0%% after %d repeats (cold input %llu tokens)%s%s",
                row->requests-1,(unsigned long long)row->cold.prompt_tokens,note,kind);
        } else if (k==0 && row->status<0) strcpy(row->detail,"reply does not contain \"modelcheck-ok\"");
        if (k==1) {
            char reason[350];
            snprintf(reason,sizeof(reason),"%.349s",row->detail);
            snprintf(row->detail,sizeof(row->detail),"json_mode=%s%s%s",prompt ? "prompt":"native",*reason ? ": ":"",reason);
        }
        row->ms=cc_now()-start;
    }
    chacha_client_free(cl);
}

static const char *state[]={"FAIL","SKIP","PASS"};
static const char *styles[]={"31;1","33","32"};

static void paint(const char *style,const char *s) {
    if (color && style && *s) printf("\033[%sm%s\033[0m",style,s);
    else fputs(s,stdout);
}

static void progress(const model *m) {
    paint("2","done");
    printf("  %s  ",m->name);
    if (*m->skip) {
        char text[280];
        snprintf(text,sizeof(text),"SKIP (%s)",m->skip);
        paint("33",text);
    } else for (int i=0;i<count;i++) {
        int k=order[i],s=m->rows[k].status+1;
        printf("%s%s=",i ? " ":"",cases[k]);
        paint(styles[s],state[s]);
    }
    putchar('\n');
    fflush(stdout);
}

typedef struct { const char *text,*style; } cell;

static void table(const model *models,size_t n) {
    const char *titles[]={"TEXT","JSON","CACHE","TOOL","PRICING"};
    const char *headers[8]={"NAME","PROVIDER","MODEL","KEY","API BASE","PRICE"};
    int widths[8]={0},cols=list ? 6:count+3;
    if (!list) {
        headers[0]="MODEL";
        for (int j=0;j<count;j++) headers[j+2]=titles[columns[j]];
        headers[cols-1]="COST";
    }
    // Measure UTF-8 code points before adding terminal escapes.
    for (int pass=0;pass<2;pass++) for (size_t i=0;i<=n;i++) {
        cell cells[8];
        char key[280],values[6][80];
        if (!i) {
            for (int j=0;j<cols;j++) cells[j]=(cell){headers[j],"1"};
        } else {
            const model *m=models+i-1;
            const stream_case *t=m->cfg;
            cells[0]=(cell){m->name,!list && *m->skip ? "2":"36"};
            cells[1]=(cell){t->provider,NULL};
            if (list) {
                snprintf(key,sizeof(key),"SKIP: %s",m->skip);
                cells[2]=(cell){t->model,NULL};
                cells[3]=*m->skip ? (cell){key,"33"}:(cell){t->key_ref,"32"};
                cells[4]=t->base ? (cell){t->base,NULL}:(cell){"(provider default)","2"};
                cells[5]=(cell){m->price,m->price_color};
            } else {
                double cost=0;
                const char *currency=NULL;
                bool mixed=false;
                for (int j=0;j<count;j++) {
                    const result *r=m->rows+columns[j];
                    int s=r->status+1;
                    char hit[36]="",duration[36]="";
                    if (r->rate) snprintf(hit,sizeof(hit)," %.1f%%",100*hit_rate(r));
                    if (r->status>0) snprintf(duration,sizeof(duration)," %.1fs",r->ms/1000.);
                    snprintf(values[j],80,"%s%s%s",state[s],hit,duration);
                    cells[j+2]=(cell){values[j],styles[s]};
                    if (*r->currency) {
                        if (currency && !EQ(currency,r->currency)) mixed=true;
                        currency=r->currency;
                        cost+=r->cost;
                    }
                }
                cells[cols-1]=(cell){"-","2"};
                if (currency && !mixed) {
                    snprintf(values[5],80,"%s%.4f",symbol(currency),cost);
                    cells[cols-1]=(cell){values[5],NULL};
                }
            }
        }
        for (int j=0;j<cols;j++) {
            int len=0;
            for (const char *p=cells[j].text;*p;p++) if ((*p&192)!=128) len++;
            if (len>widths[j]) widths[j]=len;
            if (pass) {
                paint(cells[j].style,cells[j].text);
                if (j+1<cols) for (int pad=widths[j]-len+2;pad;pad--) putchar(' ');
            }
        }
        if (pass) putchar('\n');
    }
}

static int summary(const model *models,size_t n) {
    int totals[3]={0};
    bool details=false,skipped=false;
    for (size_t i=0;i<n;i++) for (int j=0;j<count;j++) {
        const model *m=models+i;
        int k=order[j];
        const result *r=m->rows+k;
        int s=r->status+1;
        totals[s]++;
        if (!r->status || (r->status>0 && !verbose && k!=2)) continue;
        if (!details) { putchar('\n'); paint("1","Details:"); putchar('\n'); details=true; }
        printf("- ");
        paint("36",m->name);
        printf(" %s ",cases[k]);
        paint(styles[s],state[s]);
        printf(": %s\n",r->detail);
        if ((verbose || r->status<0) && *r->response) {
            char line[340];
            snprintf(line,sizeof(line),"    response: %s",r->response);
            paint("2",line);
            putchar('\n');
        }
    }
    for (size_t i=0;i<n;i++) if (*models[i].skip) {
        if (!skipped) {
            putchar('\n');
            if (color) printf("\033[33m");
            printf("Skipped (missing credentials): ");
        } else printf(", ");
        printf("%s",models[i].name);
        skipped=true;
    }
    if (skipped) puts(color ? "\033[0m":"");
    putchar('\n');
    paint("1","Result:");
    char text[50];
    const char *labels[]={"failed","skipped","passed"};
    for (int j=0;j<3;j++) {
        int s=(j+2)%3;
        printf("%s",j ? ", ":" ");
        snprintf(text,sizeof(text),"%d %s",totals[s],labels[s]);
        paint(!s && !totals[s] ? "2":styles[s],text);
    }
    putchar('\n');
    return totals[0]!=0;
}

static void usage_json(D *d,V *obj,const char *name,const chacha_usage *u) {
    if (!u->present) return;
    V *v=yyjson_mut_obj_add_obj(d,obj,name);
    yyjson_mut_obj_add_uint(d,v,"input_tokens",u->prompt_tokens);
    yyjson_mut_obj_add_uint(d,v,"output_tokens",u->completion_tokens);
    yyjson_mut_obj_add_uint(d,v,"total_tokens",u->total_tokens);
    if (u->cached_tokens || u->cache_write_tokens) {
        V *cache=yyjson_mut_obj_add_obj(d,v,"cache");
        if (u->cached_tokens) yyjson_mut_obj_add_uint(d,cache,"cached_input_tokens",u->cached_tokens);
        if (u->cache_write_tokens) yyjson_mut_obj_add_uint(d,cache,"cache_creation_input_tokens",u->cache_write_tokens);
    }
    if (u->currency) {
        V *cost=yyjson_mut_obj_add_obj(d,v,"cost");
        yyjson_mut_obj_add_str(d,cost,"currency",u->currency);
        yyjson_mut_obj_add_bool(d,cost,"estimated",true);
        yyjson_mut_obj_add_real(d,cost,"total",u->cost);
    }
}

static bool report(const model *models,size_t n) {
    FILE *f=fopen(output,"wx");
    if (!f) { perror("modelcheck: write report"); return false; }
    D *d=yyjson_mut_doc_new(NULL);
    V *items=yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d,items);
    for (size_t i=0;i<n;i++) {
        const model *m=models+i;
        const stream_case *t=m->cfg;
        V *obj=yyjson_mut_arr_add_obj(d,items);
        yyjson_mut_obj_add_str(d,obj,"name",m->name);
        yyjson_mut_obj_add_str(d,obj,"provider",t->provider);
        yyjson_mut_obj_add_str(d,obj,"model",t->model);
        if (env_default(t->key_ref,NULL))
            yyjson_mut_obj_add_str(d,obj,"key_env",t->key_ref);
        if (t->base) yyjson_mut_obj_add_str(d,obj,"api_base",t->base);
        if (*m->skip) yyjson_mut_obj_add_str(d,obj,"skip",m->skip);
        V *rows=yyjson_mut_obj_add_arr(d,obj,"cases");
        for (int j=0;j<count;j++) {
            int k=order[j];
            const result *r=m->rows+k;
            V *v=yyjson_mut_arr_add_obj(d,rows);
            yyjson_mut_obj_add_str(d,v,"case",cases[k]);
            yyjson_mut_obj_add_str(d,v,"status",state[r->status+1]);
            yyjson_mut_obj_add_int(d,v,"duration_ns",r->ms*1000000);
            if (*m->skip || *r->detail) yyjson_mut_obj_add_str(d,v,"detail",*m->skip ? m->skip:r->detail);
            if (*r->response) yyjson_mut_obj_add_str(d,v,"response",r->response);
            usage_json(d,v,"usage",&r->usage);
            usage_json(d,v,"cold_usage",&r->cold);
            yyjson_mut_obj_add_int(d,v,"requests",r->requests);
            yyjson_mut_obj_add_real(d,v,"cost_usd",r->cost);
            if (*r->currency) yyjson_mut_obj_add_str(d,v,"currency",r->currency);
            yyjson_mut_obj_add_bool(d,v,"priced",*r->currency!=0);
            if (r->rate) yyjson_mut_obj_add_real(d,v,"cache_hit_rate",hit_rate(r));
        }
    }
    char *json=yyjson_mut_write(d,YYJSON_WRITE_PRETTY_TWO_SPACES,NULL);
    bool ok=json && fputs(json,f)>=0;
    if (fclose(f)) ok=false;
    free(json);
    yyjson_mut_doc_free(d);
    if (ok) printf("report written to %s\n",output);
    return ok;
}

static int run(const stream_case *configs,size_t size) {
    // Each worker writes only its own result. The parent reads it after wait().
    model *models=mmap(NULL,size*sizeof(model),PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    if (models==MAP_FAILED) return 2;
    size_t n=0;
    for (size_t i=0;i<size;i++) {
        const stream_case *t=configs+i;
        model *m=models+n;
        snprintf(m->name,sizeof(m->name),"%s/%s",t->name,t->label ?: t->model);
        if (!matches(m->name,t->model)) continue;
        describe(m,t);
        n++;
    }
    int rc=0;
    if (!n) {
        fprintf(stderr,"modelcheck: no models match --only %s\n",only ?: "");
        rc=2;
    } else if (list) table(models,n);
    else {
        pid_t ids[32];
        model *running[32];
        int active=0;
        for (size_t i=0;i<n || active;) {
            while (!rc && i<n && active<parallel) {
                model *m=models+i++;
                if (*m->skip) { progress(m); continue; }
                pid_t id=fork();
                if (!id) { check_model(m); _exit(0); }
                if (id<0) { perror("modelcheck: fork"); rc=2; break; }
                ids[active]=id;
                running[active++]=m;
            }
            if (!active) break;
            int status;
            pid_t id=wait(&status);
            if (id<0 && errno==EINTR) continue;
            if (id<0) { rc=2; break; }
            for (int j=0;j<active;j++) if (ids[j]==id) {
                if (status) { fprintf(stderr,"modelcheck: worker failed for %s\n",running[j]->name); rc=2; }
                else progress(running[j]);
                ids[j]=ids[--active];
                running[j]=running[active];
                break;
            }
        }
        if (!rc) {
            putchar('\n');
            table(models,n);
            rc=summary(models,n);
            if (output && !report(models,n)) rc=2;
        }
    }
    munmap(models,size*sizeof(model));
    return rc;
}

int main(int argc,char **argv) {
    arguments a={argc,argv};
    if (flag(a,"help")) {
        puts("modelcheck [--config FILE] [--only SUBSTR,...] [--cases text,json,cache,tool,pricing]\n"
             "           [--parallel N] [--json FILE] [--list] [-v] [--color auto|always|never]");
        return 0;
    }
    if (!valid_options(a,1,argc,"config= only= json= list parallel= cases= color= v")) return 2;
    only=option(a,"only",NULL);
    output=option(a,"json",NULL);
    list=flag(a,"list");
    verbose=flag(a,"v");
    const char *mode=option(a,"color","auto");
    if (EQ(mode,"auto")) color=isatty(STDOUT_FILENO) && !env_default("NO_COLOR",NULL) && !EQ(env_default("TERM",""),"dumb");
    else if (EQ(mode,"always")) color=true;
    else if (!EQ(mode,"never")) {
        fprintf(stderr,"modelcheck: invalid --color \"%s\"; use auto, always, or never\n",mode);
        return 2;
    }
    parallel=number(a,"parallel",4);
    if (!parallel) parallel=1;
    if (parallel>32) parallel=32;
    int column_count=0;
    char *names=strdup(option(a,"cases","text,json,cache,tool,pricing"));
    bool selected[5]={0};
    for (char *p=strtok(names,",");p;p=strtok(NULL,",")) {
        p+=strspn(p," \t");
        size_t len=strlen(p);
        while (len && isspace((unsigned char)p[len-1])) p[--len]=0;
        if (!len) continue;
        int k=0;
        while (k<5 && !EQ(cases[k],p)) k++;
        if (k==5) { fprintf(stderr,"modelcheck: unknown case \"%s\"\n",p); free(names); return 2; }
        if (!selected[k]) {
            columns[column_count++]=k;
            if (k!=4) order[count++]=k;
        }
        selected[k]=true;
    }
    free(names);
    if (selected[4]) order[count++]=4;
    if (!count) return 2;
    return model_config(option(a,"config","../uniai/cmd/modelcheck/config.example.yaml"),run);
}
