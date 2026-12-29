#include "openai_internal.h"
#include <mbedtls/base64.h>
#include <ctype.h>
#include <strings.h>

typedef yyjson_mut_val val;
typedef yyjson_mut_doc doc;
#define EQ(a,b) (!strcmp((a),(b)))
#define ADD(x) do { if (!(x)) goto memory; } while (0)
#define INVALID(msg) do { cc_fail(c,CHACHA_CONFIG,msg); goto out; } while (0)

static bool schema(doc *d,val *v,unsigned depth) {
    if (depth>64) return false;
    size_t i,n;
    val *key,*it;
    yyjson_mut_arr_foreach(v,i,n,it) if (!schema(d,it,depth+1)) return false;
    if (!yyjson_mut_is_obj(v)) return true;
    yyjson_mut_obj_remove_key(v,"additionalProperties");
    yyjson_mut_obj_foreach(v,i,n,key,it) if (!schema(d,it,depth+1)) return false;
    val *type=yyjson_mut_obj_get(v,"type");
    const char *s=yyjson_mut_get_str(type);
    bool nullable=false;
    yyjson_mut_arr_foreach(type,i,n,it) {
        if (yyjson_mut_equals_str(it,"null")) nullable=true;
        else if (!s) s=yyjson_mut_get_str(it);
    }
    if (!s && !type) {
        if (yyjson_mut_obj_get(v,"properties")) s="OBJECT";
        else if (yyjson_mut_obj_get(v,"items")) s="ARRAY";
    }
    if (nullable && !yyjson_mut_obj_put(v,yyjson_mut_str(d,"nullable"),yyjson_mut_true(d))) return false;
    if (s) {
        val *u=yyjson_mut_strcpy(d,s);
        if (!u) return false;
        for (char *p=(char *)yyjson_mut_get_str(u);*p;p++) *p=toupper((unsigned char)*p);
        if (!yyjson_mut_obj_put(v,yyjson_mut_str(d,"type"),u)) return false;
        if (!strcasecmp(s,"array") && !yyjson_mut_obj_get(v,"items") && !yyjson_mut_obj_add_obj(d,v,"items")) return false;
    }
    return true;
}

static val *argument(doc *d,const char *s,const char *key) {
    if (!s || !*s) return yyjson_mut_obj(d);
    yyjson_doc *src=yyjson_read(s,strlen(s),0);
    if (!src) {
        val *v=yyjson_mut_obj(d);
        return v && yyjson_mut_obj_add_str(d,v,key,s) ? v:NULL;
    }
    val *v=yyjson_val_mut_copy(d,yyjson_doc_get_root(src));
    yyjson_doc_free(src);
    return v;
}

static val *signature(doc *d,const chacha_tool_call *t) {
    if (t->thought_signature && *t->thought_signature) return yyjson_mut_str(d,t->thought_signature);
    const char *p=t->id ? strstr(t->id,"|ts:"):NULL;
    if (!p) return NULL;
    size_t n=strlen(p+4),len;
    unsigned char *buf=malloc(n+5);
    if (!buf) return NULL;
    for (size_t i=0;i<n;i++) buf[i]=p[4+i]=='-' ? '+':p[4+i]=='_' ? '/':p[4+i];
    while (n%4) buf[n++]='=';
    val *v=NULL;
    if (!mbedtls_base64_decode(buf,n,&len,buf,n) && len && !memchr(buf,0,len))
        v=yyjson_mut_strncpy(d,(char *)buf,len);
    free(buf);
    return v;
}

static const char *lookup(const chacha_request *q,size_t upto,const char *id) {
    if (!id || !*id) return NULL;
    while (upto) {
        const chacha_message *m=q->messages+--upto;
        for (size_t j=0;j<m->tool_call_count;j++) {
            const chacha_tool_call *t=m->tool_calls+j;
            if (!t->id) continue;
            const char *suffix=strstr(t->id,"|ts:");
            if (EQ(id,t->id) || ((!t->thought_signature || !*t->thought_signature) && suffix && strlen(id)==(size_t)(suffix-t->id) && !strncmp(t->id,id,strlen(id)))) return t->name;
        }
    }
    return NULL;
}

char *cc_gemini_payload(call *c,size_t *len) {
    const chacha_request *q=c->req;
    const chacha_options *o=&q->options;
    doc *d=yyjson_mut_doc_new(NULL);
    char *body=NULL;
    yyjson_doc *raw=NULL;
    ADD(d);
    val *root=yyjson_mut_obj(d), *contents=yyjson_mut_arr(d), *sys=NULL, *parts=NULL;
    ADD(root && contents && yyjson_mut_obj_add_val(d,root,"contents",contents));
    yyjson_mut_doc_set_root(d,root);
    const char *last="";
    for (size_t i=0;i<q->message_count;i++) {
        const chacha_message *m=q->messages+i;
        const char *role=m->role ? m->role:"", *text=m->content ? m->content:"";
        bool model=EQ(role,"assistant"), tool=EQ(role,"tool"), system=EQ(role,"system");
        if (!model && !tool && !system && !EQ(role,"user")) INVALID("invalid Gemini role");
        if (m->cache_breakpoint || m->cache_ttl || m->image_url || (m->image_base64 && !EQ(role,"user")) ||
            (m->tool_call_count && (!model || !m->tool_calls))) INVALID("unsupported Gemini message fields");
        if (!tool && !text[strspn(text," \n\r\t")] && !m->image_base64 && !m->tool_call_count) continue;
        if (system) {
            if (!sys) {
                val *v=yyjson_mut_obj_add_obj(d,root,"systemInstruction");
                ADD(v);
                sys=yyjson_mut_obj_add_arr(d,v,"parts");
            }
            val *part=yyjson_mut_arr_add_obj(d,sys);
            ADD(part && yyjson_mut_obj_add_str(d,part,"text",text));
            continue;
        }
        const char *target=model ? "model":"user";
        if (!EQ(target,last)) {
            val *v=yyjson_mut_arr_add_obj(d,contents);
            ADD(v && yyjson_mut_obj_add_str(d,v,"role",target));
            parts=yyjson_mut_obj_add_arr(d,v,"parts");
            ADD(parts);
            last=target;
        }
        if (tool) {
            const char *name=lookup(q,i,m->tool_call_id);
            if (!name) INVALID("unknown Gemini tool_call_id");
            val *part=yyjson_mut_arr_add_obj(d,parts);
            val *res=yyjson_mut_obj_add_obj(d,part,"functionResponse");
            ADD(res && yyjson_mut_obj_add_str(d,res,"name",name));
            ADD(yyjson_mut_obj_add_val(d,res,"response",argument(d,text,"content")));
        } else if (text[strspn(text," \r\n\t")]) {
            val *part=yyjson_mut_arr_add_obj(d,parts);
            ADD(part && yyjson_mut_obj_add_str(d,part,"text",text));
        }
        if (m->image_base64) {
            val *part=yyjson_mut_arr_add_obj(d,parts);
            val *img=yyjson_mut_obj_add_obj(d,part,"inlineData");
            ADD(img && yyjson_mut_obj_add_str(d,img,"mimeType",m->image_mime_type ? m->image_mime_type:"image/png"));
            ADD(yyjson_mut_obj_add_str(d,img,"data",m->image_base64));
        }
        for (size_t j=0;j<m->tool_call_count;j++) {
            const chacha_tool_call *t=m->tool_calls+j;
            val *sig=signature(d,t);
            if (!t->name || !*t->name || (!j && !sig)) INVALID("Gemini tool call requires name and first thought signature");
            val *part=yyjson_mut_arr_add_obj(d,parts);
            val *fn=yyjson_mut_obj_add_obj(d,part,"functionCall");
            ADD(fn && yyjson_mut_obj_add_str(d,fn,"name",t->name));
            ADD(yyjson_mut_obj_add_val(d,fn,"args",argument(d,t->arguments,"raw")));
            if (sig) ADD(yyjson_mut_obj_add_val(d,part,"thoughtSignature",sig));
        }
    }
    if (!c->count && !yyjson_mut_arr_size(contents)) INVALID("non-system message required");
    if (q->tool_count) {
        val *tools=yyjson_mut_obj_add_arr(d,root,"tools"), *group=yyjson_mut_arr_add_obj(d,tools);
        val *decl=cc_tools(c,d,true);
        if (!decl) goto out;
        size_t i,n;
        val *fn;
        yyjson_mut_arr_foreach(decl,i,n,fn) {
            val *p=yyjson_mut_obj_get(fn,"parameters");
            if (!p) {
                p=yyjson_mut_obj_add_obj(d,fn,"parameters");
                ADD(p && yyjson_mut_obj_add_obj(d,p,"properties"));
            }
            if (!schema(d,p,0)) INVALID("invalid Gemini tool schema");
        }
        ADD(group && yyjson_mut_obj_add_val(d,group,"functionDeclarations",decl));
        const char *choice=q->tool_choice;
        if (choice) {
            val *cfg=yyjson_mut_obj_add_obj(d,root,"toolConfig");
            val *f=yyjson_mut_obj_add_obj(d,cfg,"functionCallingConfig");
            const char *mode=EQ(choice,"auto") ? "AUTO":EQ(choice,"none") ? "NONE":"ANY";
            ADD(f && yyjson_mut_obj_add_str(d,f,"mode",mode));
            if (EQ(mode,"ANY") && !EQ(choice,"required")) {
                val *names=yyjson_mut_obj_add_arr(d,f,"allowedFunctionNames");
                ADD(names && yyjson_mut_arr_add_str(d,names,choice));
            }
        }
    }
    const char *model=q->model;
    bool helium=strstr(model,"gemini-helium"), extra=helium || strstr(model,"gemini-4-neon") || strstr(model,"gemini-4-hydrogen");
    bool four=extra || strstr(model,"gemini-4-carbon") || strstr(model,"gemini-4-argon");
    val *gen=yyjson_mut_obj(d);
    ADD(gen);
    if (!four && o->temperature) ADD(yyjson_mut_obj_add_real(d,gen,"temperature",*o->temperature));
    if (!four && o->top_p) ADD(yyjson_mut_obj_add_real(d,gen,"topP",*o->top_p));
    if (o->max_tokens) ADD(yyjson_mut_obj_add_int(d,gen,"maxOutputTokens",*o->max_tokens));
    if (o->stop_count) {
        val *arr=yyjson_mut_obj_add_arr(d,gen,"stopSequences");
        for (size_t i=0;i<o->stop_count;i++) ADD(o->stop[i] && yyjson_mut_arr_add_str(d,arr,o->stop[i]));
    }
    if (o->raw_json) {
        raw=yyjson_read(o->raw_json,strlen(o->raw_json),0);
        yyjson_val *v=yyjson_doc_get_root(raw);
        if (!yyjson_is_obj(v)) INVALID("invalid Gemini options");
        int64_t k=yyjson_get_sint(yyjson_obj_get(v,"top_k")),n=yyjson_get_sint(yyjson_obj_get(v,"n"));
        if (n<=0) n=yyjson_get_sint(yyjson_obj_get(v,"candidate_count"));
        if (k>0 && !four) ADD(yyjson_mut_obj_add_int(d,gen,"topK",k));
        if (n>0) ADD(yyjson_mut_obj_add_int(d,gen,"candidateCount",n));
        const char *mime=cc_string(v,"response_mime_type");
        if (*mime) ADD(yyjson_mut_obj_add_str(d,gen,"responseMimeType",mime));
        yyjson_val *response=yyjson_obj_get(v,"response_schema");
        if (response) {
            val *p=yyjson_is_str(response) ? argument(d,yyjson_get_str(response),"raw"):yyjson_val_mut_copy(d,response);
            if (!p || !schema(d,p,0)) INVALID("invalid Gemini schema");
            ADD(yyjson_mut_obj_add_val(d,gen,"responseSchema",p));
        }
    }
    const char *eff=o->reasoning_effort;
    if (eff || o->reasoning_budget || o->reasoning_details) {
        val *thinking=yyjson_mut_obj_add_obj(d,gen,"thinkingConfig");
        ADD(thinking);
        if (o->reasoning_details) ADD(yyjson_mut_obj_add_bool(d,thinking,"includeThoughts",true));
        if (eff && o->reasoning_budget) INVALID("conflicting reasoning options");
        if (!strncmp(model,"gemini-2.5",10) && (eff || o->reasoning_budget)) {
            int budget=o->reasoning_budget ? *o->reasoning_budget:EQ(eff,"none") ? 0:EQ(eff,"minimal") ? 1024:
                EQ(eff,"low") ? 4096:EQ(eff,"medium") ? 16384:EQ(eff,"high") ? 24576:-2;
            bool flash=strstr(model,"flash");
            if (budget!=-1 && (budget<(flash ? 0:128) || budget>(flash ? 24576:32768) ||
                (strstr(model,"flash-lite") && budget && budget<512))) INVALID("invalid Gemini budget");
            ADD(yyjson_mut_obj_add_int(d,thinking,"thinkingBudget",budget));
        } else if (eff || o->reasoning_budget) {
            bool three=!strncmp(model,"gemini-3",8);
            if (o->reasoning_budget || (!four && !three) || !(EQ(eff,"low") || EQ(eff,"medium") || EQ(eff,"high") ||
                (EQ(eff,"minimal") && (helium || (three && !strstr(model,"gemini-3.8-flash")))) ||
                (extra && EQ(eff,"xhigh")))) INVALID("unsupported Gemini thinking level");
            ADD(yyjson_mut_obj_add_str(d,thinking,"thinkingLevel",eff));
        }
    }
    if (yyjson_mut_obj_size(gen)) ADD(yyjson_mut_obj_add_val(d,root,"generationConfig",gen));
    if (c->count) {
        val *wrapper=yyjson_mut_obj(d);
        char name[2048];
        if (strlen(model)>1500) INVALID("model too long");
        snprintf(name,sizeof(name),"models/%s",model);
        ADD(wrapper && yyjson_mut_obj_add_strcpy(d,root,"model",name));
        ADD(yyjson_mut_obj_add_val(d,wrapper,"generateContentRequest",root));
        yyjson_mut_doc_set_root(d,wrapper);
    }
    body=yyjson_mut_write(d,0,len);
    if (!body) INVALID("invalid Gemini request");
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"Gemini request allocation failed");
out:
    yyjson_doc_free(raw);
    yyjson_mut_doc_free(d);
    return body;
}

int cc_gemini(call *c,yyjson_val *obj) {
    if (!yyjson_is_obj(obj) || yyjson_is_obj(yyjson_obj_get(obj,"error")))
        return cc_fail(c,CHACHA_PROTOCOL,"Gemini returned an error");
    chacha_result *r=c->result;
    chacha_choice *ch=cc_choice(r,0);
    ADD(ch);
    const char *model=cc_string(obj,"modelVersion");
    if (*model || !r->model) {
        free(r->model);
        r->model=strdup(*model ? model:c->req->model);
        ADD(r->model);
    }
    yyjson_val *usage=yyjson_obj_get(obj,"usageMetadata");
    if (usage) {
        const char *keys[]={"promptTokenCount","candidatesTokenCount","totalTokenCount","cachedContentTokenCount","thoughtsTokenCount"};
        uint64_t *values[]={&r->usage.prompt_tokens,&r->usage.completion_tokens,&r->usage.total_tokens,&r->usage.cached_tokens,&c->thoughts};
        for (int i=0;i<5;i++) {
            yyjson_val *v=yyjson_obj_get(usage,keys[i]);
            if (v && (!yyjson_is_uint(v) || yyjson_get_uint(v)>INT64_MAX)) return cc_fail(c,CHACHA_PROTOCOL,"invalid Gemini usage");
            if (yyjson_get_uint(v)) *values[i]=yyjson_get_uint(v);
        }
        r->usage.present=true;
    }
    yyjson_val *candidate=yyjson_arr_get_first(yyjson_obj_get(obj,"candidates"));
    yyjson_val *parts=yyjson_obj_get(yyjson_obj_get(candidate,"content"),"parts"),*part;
    size_t i,n;
    yyjson_arr_foreach(parts,i,n,part) {
        const char *s=cc_string(part,"text");
        bool thought=yyjson_get_bool(yyjson_obj_get(part,"thought"));
        yyjson_val *fn=yyjson_obj_get(part,"functionCall");
        int kind=fn || !*s ? 0:thought ? 2:1;
        if (!c->req->on_stream || !kind || kind!=c->last_part) c->parts++;
        c->last_part=kind;
        chacha_event ev={.raw=c->raw};
        if (*s && thought && c->req->options.reasoning_details) {
            ADD(cc_save(&ch->reasoning_content,s,true));
            ev.reasoning_delta=s;
        } else if (*s && !thought) {
            buffer b={(char *)ch->text,ch->text_len,c->text_cap[0]};
            if (cc_append(c,&b,s,strlen(s),16777216)) return -1;
            ch->text=b.data; ch->text_len=b.len; c->text_cap[0]=b.cap;
            ev.text=s; ev.text_len=strlen(s);
        }
        if (fn) {
            chacha_tool_call *t=cc_tool(c,ch,ch->tool_call_count);
            if (!t) return -1;
            const char *sig=cc_string(part,"thoughtSignature");
            ADD(cc_save(&t->thought_signature,sig,false) && cc_save(&t->name,cc_string(fn,"name"),false));
            yyjson_val *args=yyjson_obj_get(fn,"args");
            t->arguments=args && !yyjson_is_null(args) ? yyjson_val_write(args,0,NULL):strdup("{}");
            ADD(t->arguments);
            size_t cap=64+2*strlen(sig), written=0;
            char *id=malloc(cap);
            ADD(id);
            t->id=id;
            size_t pos=snprintf(id,cap,"call_%zu%s",c->parts,*sig ? "|ts:":"");
            if (*sig) {
                if (mbedtls_base64_encode((unsigned char *)id+pos,cap-pos,&written,(const unsigned char *)sig,strlen(sig))) goto memory;
                for (char *p=id+pos;*p;p++) {
                    if (*p=='+') *p='-';
                    else if (*p=='/') *p='_';
                    else if (*p=='=') { *p=0; break; }
                }
            }
            ev.tool_delta=t;
        }
        if (c->req->on_stream && (ev.text || ev.reasoning_delta || ev.tool_delta) && cc_emit(c,ev)) return -1;
    }
    const char *block=cc_string(yyjson_obj_get(obj,"promptFeedback"),"blockReason");
    const char *reason=cc_string(candidate,"finishReason"), *finish=NULL;
    if ((*block && !EQ(block,"BLOCK_REASON_UNSPECIFIED")) || (ch->finish_reason && EQ(ch->finish_reason,"content_filter")))
        finish="content_filter";
    else if (EQ(reason,"STOP")) finish=ch->tool_call_count ? "tool_calls":"stop";
    else if (EQ(reason,"MAX_TOKENS")) finish="length";
    else if (*reason && !EQ(reason,"FINISH_REASON_UNSPECIFIED")) {
        const char *filters[]={"SAFETY","RECITATION","BLOCKLIST","PROHIBITED_CONTENT","SPII","IMAGE_SAFETY","IMAGE_PROHIBITED_CONTENT","IMAGE_RECITATION",NULL};
        for (int j=0;filters[j];j++) if (EQ(reason,filters[j])) finish="content_filter";
        if (!finish) return cc_fail(c,CHACHA_PROTOCOL,"unsupported Gemini finish reason");
    }
    if (finish) ADD(cc_save(&ch->finish_reason,finish,false));
    return 0;
memory:
    return cc_fail(c,CHACHA_MEMORY,"Gemini result allocation failed");
}
