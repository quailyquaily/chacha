#include "args.h"
#include "services.h"
#include <math.h>
#include <ctype.h>

typedef struct {
    yyjson_doc *doc;
    J *item;
    char *input;
} sample;

static double threshold,tolerance;
static double brier,abs_error;
static size_t probabilities,scores;

static bool compare_answer(J *question,J *expected,J *answer,bool validate) {
    const char *kind=STR(question,"kind");
    if (EQ(kind,"boolean")) {
        if (!yyjson_is_bool(expected)) return false;
        if (validate) return true;
        bool target=yyjson_get_bool(expected);
        J *prob=GET(answer,"probability_true");
        if (!prob) return yyjson_is_bool(GET(answer,"boolean_value")) && yyjson_is_true(GET(answer,"boolean_value"))==target;
        double p=yyjson_get_num(prob);
        probabilities++;
        brier+=(p-target)*(p-target);
        return (p>=threshold)==target;
    }
    if (EQ(kind,"choice")) {
        const char *key=yyjson_get_str(expected);
        return key && *key && GET(GET(question,"options"),key) && (validate || EQ(key,STR(answer,"selected")));
    }
    if (!EQ(kind,"score") || !yyjson_is_uint(expected) || yyjson_arr_size(GET(question,"levels"))<2 ||
        yyjson_get_uint(expected)>=yyjson_arr_size(GET(question,"levels"))) return false;
    if (validate) return true;
    double delta=fabs(yyjson_get_num(GET(answer,"score_value"))-yyjson_get_num(expected));
    scores++;
    abs_error+=delta;
    return delta<=tolerance;
}

static char *plain(J *v) {
    if (!v || yyjson_is_null(v)) return NULL;
    return yyjson_is_str(v) ? strdup(yyjson_get_str(v)):yyjson_val_write(v,0,NULL);
}

// Jina has one classification request per question. Its confidence is not
// a calibrated boolean probability.
static bool classify(chacha_client *cl,const char *model,J *item,chacha_output *result) {
    D *doc=yyjson_mut_doc_new(NULL);
    V *answers=yyjson_mut_obj(doc);
    J *k,*v;
    size_t i,n;
    bool ok=true;
    long deadline=cc_now()+cl->timeout;
    int timeout=cl->timeout;
    MEMBERS(GET(item,"questions")) {
        const char *kind=STR(v,"kind");
        bool boolean=EQ(kind,"boolean"),choice=EQ(kind,"choice");
        J *opts=GET(v,"options"),*levels=GET(v,"levels");
        size_t count=boolean ? 2:choice ? yyjson_obj_size(opts):yyjson_arr_size(levels);
        if (count<2 || count>256 || cc_now()>=deadline) { ok=false; break; }
        V *body=yyjson_mut_obj(doc),*labels=yyjson_mut_obj_add_arr(doc,body,"labels");
        const char *names[256]={0};
        yyjson_obj_iter iter=yyjson_obj_iter_with(opts);
        for (size_t j=0;j<count;j++) {
            if (choice) names[j]=yyjson_get_str(yyjson_obj_iter_next(&iter));
            J *desc=boolean ? GET(v,j ? "true_description":"false_description"):choice ? GET(opts,names[j]):yyjson_arr_get(levels,j);
            char *label=plain(desc);
            if (!label || !*label) ok=false;
            else {
                for (size_t m=0;m<j;m++) if (EQ(label,yyjson_mut_get_str(yyjson_mut_arr_get(labels,m)))) ok=false;
                yyjson_mut_arr_add_strcpy(doc,labels,label);
            }
            free(label);
            if (!ok) break;
        }
        if (!ok) break;
        char *inst=plain(GET(v,"instructions")),*state=plain(GET(item,"state"));
        if (!inst || !state) { free(inst); free(state); ok=false; break; }
        size_t len=strlen(inst)+strlen(state)+80;
        char *text=malloc(len);
        if (text) snprintf(text,len,"判断要求：%s\n待分类内容：%s",inst,state);
        free(inst);
        free(state);
        if (!text) { ok=false; break; }
        yyjson_mut_arr_add_strcpy(doc,yyjson_mut_obj_add_arr(doc,body,"input"),text);
        free(text);
        char *json=yyjson_mut_val_write(body,0,NULL);
        chacha_job job={.operation=CHACHA_CLASSIFY,.model=model,.input_json=json};
        chacha_output out={0};
        long left=deadline-cc_now();
        cl->timeout=left;
        ok=left>0 && chacha_run(cl,&job,&out,NULL);
        free(json);
        yyjson_doc *response=ok ? yyjson_read(out.json,strlen(out.json),0):NULL;
        J *row=yyjson_arr_get_first(yyjson_doc_get_root(response));
        size_t j=0;
        while (j<count && !EQ(yyjson_mut_get_str(yyjson_mut_arr_get(labels,j)),STR(row,"prediction"))) j++;
        ok=ok && j<count && !NUM(row,"index");
        if (ok) {
            V *a=yyjson_mut_obj_add_obj(doc,answers,yyjson_get_str(k));
            if (boolean) yyjson_mut_obj_add_bool(doc,a,"boolean_value",j!=0);
            else if (choice) yyjson_mut_obj_add_str(doc,a,"selected",names[j]);
            else yyjson_mut_obj_add_uint(doc,a,"score_value",j);
            cc_merge_usage(&result->usage,&out.usage);
        }
        yyjson_doc_free(response);
        chacha_output_free(&out);
        if (!ok) break;
    }
    cl->timeout=timeout;
    if (ok) result->json=yyjson_mut_val_write(answers,0,NULL);
    yyjson_mut_doc_free(doc);
    return result->json!=NULL;
}

static char *prepare(J *item,const char *effort,int tokens,const char *inference) {
    J *questions=GET(item,"questions"),*expected=GET(item,"expected"),*state=GET(item,"state");
    if (!*STR(item,"id") || !yyjson_obj_size(questions) || yyjson_obj_size(questions)!=yyjson_obj_size(expected) ||
        !(yyjson_is_str(state) || yyjson_is_ctn(state)) || !svc_unique(item,0)) return NULL;
    size_t i,n;
    J *k,*v;
    MEMBERS(questions) {
        J *inst=GET(v,"instructions");
        if (!yyjson_get_len(k) || !(yyjson_is_str(inst) || yyjson_is_ctn(inst)) ||
            !compare_answer(v,GET(expected,yyjson_get_str(k)),NULL,true)) return NULL;
    }
    D *d=yyjson_mut_doc_new(NULL);
    V *req=yyjson_mut_obj(d);
    yyjson_mut_obj_add_val(d,req,"state",yyjson_val_mut_copy(d,state));
    yyjson_mut_obj_add_val(d,req,"questions",yyjson_val_mut_copy(d,questions));
    if (tokens || *effort) {
        V *opts=yyjson_mut_obj_add_obj(d,req,"emulation_options");
        if (tokens) yyjson_mut_obj_add_int(d,opts,"max_tokens",tokens);
        if (*effort) yyjson_mut_obj_add_str(d,opts,"reasoning_effort",effort);
    }
    if (*inference) yyjson_mut_obj_add_str(d,req,"inference_provider",inference);
    char *json=yyjson_mut_val_write(req,0,NULL);
    yyjson_mut_doc_free(d);
    return json;
}

static chacha_client *client(const char *provider,const char *base,int timeout) {
    chacha_error err;
    if (EQ(provider,"bedrock") || EQ(provider,"azure") || EQ(provider,"cloudflare")) {
        if (base) return NULL;
        chacha_client *cl=chacha_client_from_env(provider,&err);
        if (cl) cl->timeout=timeout;
        return cl;
    }
    const char *prefix=EQ(provider,"openai_resp") ? "openai":provider;
    char key[100],url[100];
    if (strlen(prefix)>80) return NULL;
    snprintf(key,sizeof(key),"%s_API_KEY",prefix);
    for (char *p=key;*p;p++) *p=toupper((unsigned char)*p);
    strcpy(url,key);
    strcpy(url+strlen(url)-3,"BASE");
    const char *secret=getenv(key);
    if (!secret || !*secret) return NULL;
    chacha_config cfg={.provider=provider,.api_key=secret,.base_url=base ?: env_default(url,NULL),.timeout_ms=timeout};
    return chacha_client_new(&cfg,&err);
}

int main(int argc,char **argv) {
    arguments a={argc,argv};
    if (flag(a,"help")) {
        puts("evalbench [--cases FILE] [--preset NAME | --provider NAME --model ID --mode off|force|fallback]\n"
             "[--category NAME --domain NAME --language TAG --seed N --limit N] [--dry-run|--list] [--repeat N --warmup N --output FILE]");
        return 0;
    }
    if (!valid_options(a,1,argc,
        "preset= provider= model= mode= repeat= warmup= limit= seed= boolean-threshold= "
        "score-tolerance= timeout= reasoning-effort= max-tokens= inference-provider= cases= category= "
        "domain= language= list dry-run api-base= output=")) return 2;
    const char *preset=option(a,"preset",env_default("EVALUATE_PRESET",""));
    bool jev=EQ(preset,"jev"),gem=EQ(preset,"gemini-decision-1") || EQ(preset,"gemini-decision-2");
    bool native=EQ(preset,"gpt-6-luna-decisions");
    if (*preset && !jev && !gem && !native && !EQ(preset,"gpt-6-luna") && !EQ(preset,"gpt-4o-mini")) return 2;
    const char *provider=option(a,"provider",*preset ? jev ? "typesafe":gem ? "gemini":"openai":env_default("EVALUATE_PROVIDER","typesafe"));
    bool ts=EQ(provider,"typesafe"),jina=EQ(provider,"jina");
    const char *model=option(a,"model",*preset ? jev ? "jev-1.13.0":native ? "gpt-6-luna":preset:env_default("EVALUATE_MODEL",
        ts ? env_default("TYPESAFE_MODEL","jev-1.13.0"):jina ? env_default("JINA_MODEL","jina-embeddings-v5-text-small"):
        env_default(EQ(provider,"gemini") ? "GEMINI_MODEL":"OPENAI_MODEL","")));
    const char *mode=option(a,"mode",env_default("EVALUATE_EMULATION_MODE",
        ts || native || !strncmp(model,"gemini-decision-",16) ? "off":"force"));
    chacha_job job={.operation=CHACHA_EVALUATE,.model=model,
        .emulation=EQ(mode,"off") ? CHACHA_OFF:EQ(mode,"fallback") ? CHACHA_FALLBACK:CHACHA_FORCE};
    if (job.emulation==CHACHA_FORCE && !EQ(mode,"force")) return 2;
    int repeat=number(a,"repeat",1),warm=number(a,"warmup",0),limit=number(a,"limit",0);
    unsigned seed=number(a,"seed",0);
    threshold=strtod(option(a,"boolean-threshold","0.5"),NULL);
    tolerance=strtod(option(a,"score-tolerance","0.5"),NULL);
    const char *duration=option(a,"timeout",env_default("EVALUATE_TIMEOUT","90s"));
    char *suffix;
    double seconds=strtod(duration,&suffix);
    if (EQ(suffix,"ms")) seconds/=1000;
    else if (EQ(suffix,"m")) seconds*=60;
    else if (*suffix && !EQ(suffix,"s")) return 2;
    if (!(seconds>=.001 && seconds<=INT_MAX/1000 && threshold>=0 && threshold<=1 && tolerance>=0 && repeat)) return 2;
    const char *effort=option(a,"reasoning-effort",env_default("EVALUATE_REASONING_EFFORT",EQ(preset,"gpt-6-luna") ? "none":""));
    int tokens=number(a,"max-tokens",atoi(env_default("EVALUATE_MAX_TOKENS","0")));
    const char *inference=option(a,"inference-provider",env_default("EVALUATE_INFERENCE_PROVIDER",""));
    const char *path=option(a,"cases","../uniai/cmd/evalbench/cases/dataset.jsonl");
    FILE *f=fopen(path,"rb");
    if (!f) { perror("cases"); return 2; }
    sample *rows=NULL;
    size_t count=0,cap=0,line=0;
    char *buf=NULL;
    ssize_t len;
    int rc=2;
    const char *filters[]={"category","domain","language"};
    while ((len=getline(&buf,&cap,f))>=0) {
        line++;
        if (!buf[strspn(buf," \r\n\t")]) continue;
        yyjson_doc *doc=yyjson_read(buf,len,0);
        J *item=yyjson_doc_get_root(doc);
        char *input=prepare(item,effort,tokens,inference);
        bool keep=true;
        for (int i=0;i<3;i++) {
            const char *want=option(a,filters[i],NULL);
            if (want && !EQ(want,STR(item,filters[i]))) keep=false;
        }
        for (size_t i=0;i<count;i++) if (EQ(STR(rows[i].item,"id"),STR(item,"id"))) { free(input); input=NULL; break; }
        if (!input || !keep) {
            yyjson_doc_free(doc);
            if (!input) { fprintf(stderr,"invalid case at line %zu\n",line); goto done; }
            free(input);
            continue;
        }
        sample *next=realloc(rows,(count+1)*sizeof(*rows));
        if (!next) { free(input); yyjson_doc_free(doc); goto done; }
        rows=next;
        rows[count++]=(sample){doc,item,input};
    }
    if (!count || ferror(f)) { fprintf(stderr,"no matching cases\n"); goto done; }
    if (seed) for (size_t i=count-1;i;i--) {
        seed=seed*1664525u+1013904223u;
        size_t j=seed%(i+1);
        sample swap=rows[i]; rows[i]=rows[j]; rows[j]=swap;
    }
    size_t n=limit && (size_t)limit<count ? (size_t)limit:count;
    if (flag(a,"list") || flag(a,"dry-run")) {
        if (flag(a,"list")) for (size_t i=0;i<n;i++) printf("%s %s %s %s\n",STR(rows[i].item,"id"),
            STR(rows[i].item,"category"),STR(rows[i].item,"domain"),STR(rows[i].item,"language"));
        printf("cases=%zu requests=%zu\n",n,n*repeat+warm);
        rc=0;
        goto done;
    }
    if (!*model) { fprintf(stderr,"model required\n"); goto done; }
    chacha_client *cl=client(provider,option(a,"api-base",env_default("EVALUATE_API_BASE",NULL)),seconds*1000);
    if (!cl) { fprintf(stderr,"missing credentials or invalid provider configuration\n"); goto done; }
    const char *output=option(a,"output",NULL);
    FILE *report=output ? fopen(output,"wx"):stdout;
    if (!report) { chacha_client_free(cl); goto done; }
    D *d=yyjson_mut_doc_new(NULL);
    V *summary=yyjson_mut_obj(d),*results=yyjson_mut_obj_add_arr(d,summary,"results");
    size_t hits=0,total=0,errors=0;
    chacha_usage usage={0};
    for (size_t i=0;i<warm+n*repeat;i++) {
        sample *row=rows+(i<(size_t)warm ? i:(i-warm))%n;
        job.input_json=row->input;
        chacha_output out={0};
        chacha_error err={0};
        long start=cc_now();
        bool ok=jina ? classify(cl,model,row->item,&out):chacha_run(cl,&job,&out,&err);
        long elapsed=cc_now()-start;
        if (i>=(size_t)warm) {
            yyjson_doc *answers=ok ? yyjson_read(out.json,strlen(out.json),0):NULL;
            J *k,*v;
            size_t j,m,matched=0;
            yyjson_obj_foreach(GET(row->item,"questions"),j,m,k,v) {
                const char *key=yyjson_get_str(k);
                if (ok && compare_answer(v,GET(GET(row->item,"expected"),key),GET(yyjson_doc_get_root(answers),key),false)) matched++;
                total++;
            }
            hits+=matched;
            errors+=!ok;
            cc_merge_usage(&usage,&out.usage);
            V *r=yyjson_mut_arr_add_obj(d,results);
            yyjson_mut_obj_add_str(d,r,"id",STR(row->item,"id"));
            yyjson_mut_obj_add_int(d,r,"ms",elapsed);
            yyjson_mut_obj_add_int(d,r,"matched",matched);
            yyjson_mut_obj_add_int(d,r,"http_status",err.http_status);
            if (ok) yyjson_mut_obj_add_val(d,r,"answers",yyjson_val_mut_copy(d,yyjson_doc_get_root(answers)));
            else yyjson_mut_obj_add_int(d,r,"error",err.code ?: CHACHA_PROTOCOL);
            yyjson_doc_free(answers);
        }
        chacha_output_free(&out);
    }
    yyjson_mut_obj_add_str(d,summary,"provider",provider);
    yyjson_mut_obj_add_str(d,summary,"model",model);
    yyjson_mut_obj_add_uint(d,summary,"errors",errors);
    yyjson_mut_obj_add_real(d,summary,"accuracy",(double)hits/total);
    yyjson_mut_obj_add_uint(d,summary,"tokens",usage.total_tokens);
    if (probabilities) yyjson_mut_obj_add_real(d,summary,"brier",brier/probabilities);
    if (scores) yyjson_mut_obj_add_real(d,summary,"score_mae",abs_error/scores);
    if (usage.currency) {
        yyjson_mut_obj_add_real(d,summary,"cost",usage.cost);
        yyjson_mut_obj_add_str(d,summary,"currency",usage.currency);
    }
    char *json=yyjson_mut_val_write(summary,0,NULL);
    rc=!json || fprintf(report,"%s\n",json)<0 || errors;
    if (fclose(report)) rc=1;
    free(json);
    yyjson_mut_doc_free(d);
    chacha_client_free(cl);
done:
    for (size_t i=0;i<count;i++) { free(rows[i].input); yyjson_doc_free(rows[i].doc); }
    free(rows);
    free(buf);
    fclose(f);
    return rc;
}
