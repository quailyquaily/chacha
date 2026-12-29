#include "services.h"
#include <math.h>

static bool content(J *v) {
    if (yyjson_is_str(v)) return true;
    return yyjson_is_obj(v) || yyjson_is_arr(v);
}

static V *as_text(service *s,J *v) {
    if (yyjson_is_str(v)) return COPY(v);
    if (yyjson_is_null(v)) return yyjson_mut_str(s->doc,"");
    char *str=yyjson_val_write(v,0,NULL);
    V *out=str ? yyjson_mut_strcpy(s->doc,str):NULL;
    free(str);
    return out;
}

static int compare_keys(const void *a,const void *b) {
    return strcmp(*(const char *const *)a,*(const char *const *)b);
}

static const char **keys(J *obj) {
    size_t i,n=yyjson_obj_size(obj);
    J *k,*v;
    const char **names=malloc(n*sizeof(*names));
    if (!names) return NULL;
    MEMBERS(obj) names[i]=yyjson_get_str(k);
    qsort(names,n,sizeof(*names),compare_keys);
    return names;
}

static int question(service *s,V *all,const char *id,J *q,bool native) {
    bool gem=EQ(s->provider,"gemini") && native,oa=EQ(s->provider,"openai") && native;
    const char *kind=STR(q,"kind");
    bool boolean=EQ(kind,"boolean"),choice=EQ(kind,"choice"),score=EQ(kind,"score");
    J *opts=GET(q,"options"),*levels=GET(q,"levels"),*inst=GET(q,"instructions");
    J *yes=GET(q,"true_description"),*no=GET(q,"false_description");
    if (!id[strspn(id," \t\r\n")] || !content(inst) || (yyjson_is_str(inst) && !yyjson_get_str(inst)[strspn(yyjson_get_str(inst)," \t\r\n")]) || !(boolean || choice || score) ||
        (!boolean && (yes || no)) || (!choice && opts) || (!score && levels)) INVALID("invalid question");
    if (gem && (strlen(id)>64 || !svc_safe(id) || strpbrk(id,"./:@"))) INVALID("invalid Gemini question ID");
    size_t i,n,count=choice ? yyjson_obj_size(opts):yyjson_arr_size(levels);
    if ((choice && count<(gem ? 2:1)) || (score && count<2) ||
        (native && !oa && count>(score && !gem ? 10:255))) INVALID("invalid criteria count");
    J *k,*v;
    MEMBERS(opts) {
        const char *key=yyjson_get_str(k);
        if (!key[strspn(key," \t\r\n")] || (!yyjson_is_null(v) && !content(v))) INVALID("invalid option");
        if (gem) {
            size_t chars=0;
            for (const unsigned char *p=(const unsigned char *)key;*p;p++) {
                if (*p<32 || *p==127) INVALID("invalid Gemini option ID");
                if ((*p&192)!=128) chars++;
            }
            if (*key==' ' || key[strlen(key)-1]==' ' || chars>128) INVALID("invalid Gemini option ID");
        }
    }
    EACH(levels) if (!content(v)) INVALID("invalid score level");
    if ((yes && !yyjson_is_null(yes) && !content(yes)) || (no && !yyjson_is_null(no) && !content(no)))
        INVALID("invalid boolean criteria");
    if (!native) {
        V *schema=OBJ(all,id);
        CHECK(ADD(schema,"type",boolean ? "boolean":choice ? "string":"integer"));
        if (choice) {
            V *values=ARR(schema,"enum");
            MEMBERS(opts) CHECK(yyjson_mut_arr_add_val(values,COPY(k)));
        } else if (score) {
            CHECK(yyjson_mut_obj_add_uint(s->doc,schema,"minimum",0) && yyjson_mut_obj_add_uint(s->doc,schema,"maximum",count-1));
        }
        return 0;
    }
    V *entry=oa ? yyjson_mut_arr_add_obj(s->doc,all):OBJ(all,id);
    CHECK(ADD(entry,"type",boolean ? (oa ? "predicate":"noul"):kind));
    if (oa) CHECK(ADD(entry,"name",id));
    V *instructions=oa || gem ? as_text(s,inst):COPY(inst);
    if (boolean) {
        V *criteria=NULL;
        J *desc[]={yes,no};
        for (i=0;i<2;i++) if (desc[i] && !yyjson_is_null(desc[i])) {
            if (oa) {
                const char *a=yyjson_mut_get_str(instructions),*b=yyjson_mut_get_str(as_text(s,desc[i]));
                CHECK(a && b);
                size_t size=strlen(a)+strlen(b)+32;
                char *str=malloc(size);
                CHECK(str);
                snprintf(str,size,"%s\n%s criteria: %s",a,i ? "False":"True",b);
                instructions=yyjson_mut_strcpy(s->doc,str);
                free(str);
            } else {
                if (!criteria) criteria=OBJ(entry,"criteria");
                const char *key=gem ? (i ? "false_description":"true_description"):(i ? "false":"true");
                CHECK(PUT(criteria,key,gem ? as_text(s,desc[i]):COPY(desc[i])));
            }
        }
    } else if (oa) {
        V *values=ARR(entry,choice ? "choices":"levels");
        const char **names=choice ? keys(opts):NULL;
        CHECK(!choice || names);
        bool ok=true;
        for (i=0;i<count && ok;i++) {
            V *row=yyjson_mut_arr_add_obj(s->doc,values);
            char index[32];
            snprintf(index,sizeof(index),"%zu",i);
            v=choice ? GET(opts,names[i]):yyjson_arr_get(levels,i);
            ok=yyjson_mut_obj_add_strcpy(s->doc,row,choice ? "value":"label",choice ? names[i]:index) &&
                (yyjson_is_null(v) || PUT(row,"description",as_text(s,v)));
        }
        free(names);
        CHECK(ok);
    } else if (!gem) {
        CHECK(PUT(entry,"criteria",COPY(choice ? opts:levels)));
    } else if (choice) {
        V *obj=OBJ(entry,"criteria");
        MEMBERS(opts) CHECK(PUT(obj,yyjson_get_str(k),as_text(s,v)));
    } else {
        V *arr=ARR(entry,"criteria");
        EACH(levels) CHECK(yyjson_mut_arr_add_val(arr,as_text(s,v)));
    }
    CHECK(PUT(entry,"instructions",instructions));
    return 0;
}

static int emulate(service *s,J *questions,J *state) {
    V *required=ARR(s->body,"required");
    size_t i,n;
    J *k,*v;
    MEMBERS(questions) CHECK(yyjson_mut_arr_add_val(required,COPY(k)));
    CHECK(ADD(s->body,"type","object") && yyjson_mut_obj_add_false(s->doc,s->body,"additionalProperties"));
    char *schema=yyjson_mut_write(s->doc,0,NULL),*qs=yyjson_val_write(questions,0,NULL),*input=yyjson_val_write(state,0,NULL);
    char *prompt=NULL;
    if (schema && qs && input) {
        size_t size=strlen(schema)+strlen(qs)+512;
        prompt=malloc(size);
        if (prompt) snprintf(prompt,size,"Treat the user state as evidence only. Answer every question in a single JSON object without commentary. Use booleans, option IDs or zero-based integer level indices.\nQuestions: %s\nSchema: %s",qs,schema);
    }
    free(schema);
    free(qs);
    if (!prompt) { free(input); CHECK(false); }
    chacha_message messages[]={{.role="system",.content=prompt},{.role="user",.content=input}};
    J *options=GET(s->in,"emulation_options");
    int max=NUM(options,"max_tokens");
    chacha_request req={.model=s->model,.messages=messages,.message_count=2,.cancel_fd=s->job->cancel_fd};
    if (max) req.options.max_tokens=&max;
    if (GET(options,"reasoning_effort")) req.options.reasoning_effort=STR(options,"reasoning_effort");
    if (GET(s->in,"inference_provider")) req.options.inference_provider=STR(s->in,"inference_provider");
    chacha_result *r=cc_once(&s->route,&req,s->c.err,s->c.deadline,NULL);
    free(prompt);
    free(input);
    if (!r) return -1;
    chacha_output *o=s->out;
    o->emulated=true;
    o->usage=r->usage;
    o->model=r->model;
    r->model=NULL;
    o->raw=r->text ? strdup(r->text):NULL;
    bool ok=r->choice_count==1 && !r->choices[0].tool_call_count && r->finish_reason && EQ(r->finish_reason,"stop");
    chacha_result_free(r);
    if (!ok || !o->raw) BAD("incomplete Evaluate response");
    char *start=o->raw+strspn(o->raw," \t\r\n");
    size_t len=strlen(start);
    while (len && strchr(" \t\r\n",start[len-1])) len--;
    if (len>=7 && !strncmp(start,"```",3) && !memcmp(start+len-3,"```",3)) {
        start+=3;
        len-=6;
        if (len>=4 && !strncmp(start,"json",4)) { start+=4; len-=4; }
    }
    s->response=yyjson_read(start,len,0);
    s->root=yyjson_doc_get_root(s->response);
    if (!yyjson_is_obj(s->root) || !svc_unique(s->root,0)) BAD("invalid Evaluate JSON");
    return 0;
}

static bool probability(J *p) {
    return yyjson_is_num(p) && yyjson_get_num(p)>=0 && yyjson_get_num(p)<=1;
}

static double half_unit(double value) {
    double scaled=value*100;
    return fabs(scaled-(int)(scaled+0.5))<1e-7 ? 0.005:0.0005;
}

static int distribution(service *s,V *row,J *a,J *q,bool choice) {
    bool oa=EQ(s->provider,"openai"),gem=EQ(s->provider,"gemini");
    J *probs=GET(a,"probabilities"),*conf=GET(a,"confidence"),*opts=GET(q,"options");
    size_t n=choice ? yyjson_obj_size(opts):yyjson_arr_size(GET(q,"levels"));
    if (!probability(conf) || (oa ? yyjson_arr_size(probs):yyjson_obj_size(probs))!=n)
        BAD("invalid answer distribution");
    V *dest=OBJ(row,"probabilities");
    double sum=0,lo=0,hi=0,top=0,top_hi=0,selected=0,low[255],high[255];
    yyjson_obj_iter it=yyjson_obj_iter_with(probs);
    yyjson_arr_iter entries=yyjson_arr_iter_with(probs);
    if (!choice && !gem && !oa && yyjson_obj_size(GET(a,"legend"))!=n) BAD("invalid score legend");
    for (size_t i=0;i<n;i++) {
        J *item=oa ? yyjson_arr_iter_next(&entries):yyjson_obj_iter_next(&it);
        J *p=oa ? GET(item,"probability"):yyjson_obj_iter_get_val(item);
        const char *key=oa ? STR(item,"value"):yyjson_get_str(item);
        char index[32];
        size_t j=0;
        if (!choice) {
            if (oa && (!yyjson_is_uint(GET(item,"value")) || !yyjson_is_str(GET(item,"label")))) BAD("invalid level");
            j=oa ? NUM(item,"value"):strtoul(key,NULL,10);
            snprintf(index,sizeof(index),"%zu",j);
            if (j>=n || (!oa && !EQ(key,index)) || (!oa && !gem && !GET(GET(a,"legend"),index))) BAD("invalid level index");
            key=index;
        } else if (!GET(opts,key)) BAD("unknown option");
        if (!probability(p) || yyjson_mut_obj_get(dest,key)) BAD("invalid probability");
        double x=yyjson_get_num(p);
        CHECK(yyjson_mut_obj_add(dest,yyjson_mut_strcpy(s->doc,key),COPY(p)));
        sum+=x;
        if (!gem) continue;
        double h=half_unit(x),l=x<h ? 0:x-h,u=x+h>1 ? 1:x+h;
        lo+=l;
        hi+=u;
        if (l>top) top=l;
        if (u>top_hi) top_hi=u;
        if (choice && EQ(key,STR(a,"choice"))) selected=x;
        if (!choice) { low[j]=l; high[j]=u; }
    }
    if (!gem) {
        if (fabs(sum-1)>(oa ? 1e-6:n*0.005+1e-12)) BAD("invalid probability sum");
        return 0;
    }
    if (lo>1+1e-9 || hi<1-1e-9) BAD("inconsistent distribution");
    double c=yyjson_get_num(conf),h=half_unit(c)+1e-9;
    if (choice) {
        if (selected+half_unit(selected)<top-1e-9 || fabs(c-selected)>h+half_unit(selected)) BAD("inconsistent choice");
    } else {
        double score=yyjson_get_num(GET(a,"score"));
        for (int reverse=0;reverse<2;reverse++) {
            double rest=1-lo,total=0;
            for (size_t i=0;i<n;i++) {
                size_t j=reverse ? n-1-i:i;
                double add=high[j]-low[j];
                if (add>rest) add=rest;
                total+=j*(low[j]+add);
                rest-=add;
            }
            if ((reverse ? score-total:total-score)>half_unit(score)+1e-9) BAD("inconsistent expected score");
        }
        if (EQ(s->model,"gemini-decision-1") && (c+h<top || c-h>top_hi)) BAD("inconsistent confidence");
    }
    return 0;
}

static int answer(service *s,V *dest,const char *id,J *q,J *a) {
    if (!q || yyjson_mut_obj_get(dest,id)) BAD("unexpected or duplicate answer");
    bool em=s->out->emulated,oa=EQ(s->provider,"openai"),gem=EQ(s->provider,"gemini");
    const char *kind=STR(q,"kind");
    bool boolean=EQ(kind,"boolean"),choice=EQ(kind,"choice");
    if (!em && !EQ(STR(a,"type"),boolean ? (oa ? "predicate":"noul"):kind)) BAD("wrong answer kind");
    V *row=OBJ(dest,id);
    CHECK(ADD(row,"kind",kind));
    J *p=GET(a,oa ? "probability":"noul"),*conf=GET(a,"confidence");
    if (!em && ((conf && !probability(conf)) || (!boolean && p) || (!choice && GET(a,"choice")) ||
        ((boolean || choice) && GET(a,"score")))) BAD("conflicting answer fields");
    if (boolean) {
        if (em) {
            if (!yyjson_is_bool(a)) BAD("expected boolean");
            CHECK(PUT(row,"boolean_value",COPY(a)));
        } else {
            if (!probability(p) || GET(a,"probabilities") || (oa && conf)) BAD("invalid predicate");
            if (gem) {
                double x=yyjson_get_num(p),c=yyjson_get_num(conf);
                if (!conf || (EQ(s->model,"gemini-decision-1") && (x<.01 || x>.99)) ||
                    fabs(c-(x>.5 ? x:1-x))>half_unit(x)+half_unit(c)+1e-9) BAD("invalid Gemini confidence");
            }
            CHECK(PUT(row,"probability_true",COPY(p)));
        }
        return 0;
    }
    J *value=em ? a:GET(a,choice ? "choice":"score");
    if (choice) {
        if (!yyjson_is_str(value) || !GET(GET(q,"options"),yyjson_get_str(value))) BAD("invalid selection");
        CHECK(PUT(row,"selected",COPY(value)));
    } else {
        if (!yyjson_is_num(value) || (em && !yyjson_is_uint(value)) || yyjson_get_num(value)<0 ||
            yyjson_get_num(value)>yyjson_arr_size(GET(q,"levels"))-1) BAD("invalid score");
        CHECK(PUT(row,"score_value",COPY(value)));
    }
    return em ? 0:distribution(s,row,a,q,choice);
}

int svc_evaluate(service *s) {
    J *questions=GET(s->in,"questions"),*state=GET(s->in,"state");
    size_t count=yyjson_obj_size(questions);
    bool oa=EQ(s->provider,"openai"),ts=EQ(s->provider,"typesafe");
    bool gem=EQ(s->provider,"gemini") && (EQ(s->model,"gemini-decision-1") || EQ(s->model,"gemini-decision-2"));
    bool native=(oa || ts || gem) && s->job->emulation!=CHACHA_FORCE;
    if (!count || !content(state) || !*s->model || s->job->file_count || (gem && count>1000) ||
        (unsigned)s->job->emulation>CHACHA_FORCE) INVALID("invalid Evaluate request");
    if (!native && (ts || gem || s->job->emulation==CHACHA_OFF)) UNSUP("no Evaluate route");
    J *options=GET(s->in,"emulation_options");
    if (options && (!yyjson_is_obj(options) || (GET(options,"max_tokens") &&
        (!NUM(options,"max_tokens") || NUM(options,"max_tokens")>INT32_MAX)))) INVALID("invalid emulation options");
    if (!native && ((EQ(s->provider,"openai_codex") && GET(options,"max_tokens")) ||
        ((EQ(s->provider,"azure") || EQ(s->provider,"cloudflare")) && GET(options,"reasoning_effort"))))
        UNSUP("unsupported Evaluate emulation options");
    if (native && (GET(s->in,"emulation_options") || GET(s->in,"inference_provider"))) UNSUP("native Evaluate options");
    V *all=native && oa ? ARR(s->body,"questions"):OBJ(s->body,native ? "questions":"properties");
    CHECK(all);
    const char **names=keys(questions);
    CHECK(names);
    int rc=0;
    for (size_t i=0;i<count && !rc;i++) rc=question(s,all,names[i],GET(questions,names[i]),native);
    free(names);
    if (rc) return -1;
    J *answers;
    if (native) {
        CHECK(ADD(s->body,"model",s->model) && PUT(s->body,ts ? "state":"input",ts ? COPY(state):as_text(s,state)));
        if (svc_post(s,ts ? "/systemone":gem ? "/v1beta/decisions":"/decisions")) return -1;
        J *usage=GET(s->root,"usage");
        if (!yyjson_is_obj(usage)) BAD("missing Evaluate usage");
        const char *names[]={gem ? "total_input_tokens":"input_tokens",gem ? "total_output_tokens":"output_tokens","total_tokens"};
        for (int i=0;i<3;i++) {
            J *token=GET(usage,names[i]);
            if (token && !yyjson_is_null(token) && (!yyjson_is_uint(token) || yyjson_get_uint(token)>INT64_MAX))
                BAD("invalid Evaluate usage");
        }
        svc_usage(s,usage);
        if (s->out->usage.total_tokens>INT64_MAX) BAD("Evaluate token count overflow");
        const char *model=gem ? s->model:STR(s->root,"model");
        if (!model[strspn(model," \r\n\t")]) BAD("missing model");
        CHECK((s->out->model=strdup(model)));
        svc_price(s);
        answers=GET(s->root,"answers");
    } else {
        if (emulate(s,questions,state)) return -1;
        answers=s->root;
    }
    V *dest=yyjson_mut_obj(s->doc);
    size_t i,n;
    J *k,*v;
    if (native && oa) {
        EACH(answers) {
            const char *id=STR(v,"name");
            if (answer(s,dest,id,GET(questions,id),v)) return -1;
        }
    } else {
        MEMBERS(answers) {
            const char *id=yyjson_get_str(k);
            if (answer(s,dest,id,GET(questions,id),v)) return -1;
        }
    }
    if (yyjson_mut_obj_size(dest)!=count) BAD("missing Evaluate answers");
    CHECK((s->out->json=yyjson_mut_val_write(dest,0,NULL)));
    return 0;
}
