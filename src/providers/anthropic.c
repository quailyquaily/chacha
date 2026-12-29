#include "openai_internal.h"
#include <ctype.h>

typedef yyjson_mut_val val;
#define EQ(a,b) (!strcmp((a),(b)))
#define ADD(expr) do { if (!(expr)) goto memory; } while (0)
#define REJECT(msg) do { cc_fail(c,CHACHA_CONFIG,msg); goto out; } while (0)

static val *parse(yyjson_mut_doc *d,const char *json,bool array) {
    yyjson_doc *src=yyjson_read(json,strlen(json),0);
    yyjson_val *v=yyjson_doc_get_root(src);
    bool valid=array ? yyjson_arr_size(v)>0 : yyjson_is_obj(v);
    val *copy=valid ? yyjson_val_mut_copy(d,v) : NULL;
    yyjson_doc_free(src);
    return copy;
}

static bool cache(yyjson_mut_doc *d,val *part,const char *ttl) {
    val *ctrl=yyjson_mut_obj_add_obj(d,part,"cache_control");
    return ctrl && yyjson_mut_obj_add_str(d,ctrl,"type","ephemeral") &&
           (!ttl || !*ttl || yyjson_mut_obj_add_str(d,ctrl,"ttl",ttl));
}

char *cc_anthropic_payload(call *c,size_t *len) {
    const chacha_request *q=c->req;
    const chacha_options *o=&q->options;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    yyjson_doc *opts=NULL;
    char *data=NULL,*model=strdup(q->model);
    buffer system={0};
    ADD(d && model);
    for (char *p=model;*p;p++) {
        *p=tolower((unsigned char)*p);
        if (*p=='.' && p>model && isdigit(p[-1]) && isdigit(p[1])) *p='-';
    }
    val *root=yyjson_mut_obj(d);
    ADD(root);
    if (c->bedrock) {
        if (q->tool_count || q->tool_choice) {
            cc_fail(c,CHACHA_UNSUPPORTED,"Bedrock tools unsupported");
            goto out;
        }
        ADD(yyjson_mut_obj_add_str(d,root,"anthropic_version","bedrock-2023-05-31"));
    } else ADD(yyjson_mut_obj_add_str(d,root,"model",q->model));
    yyjson_mut_doc_set_root(d,root);
    val *msgs=yyjson_mut_obj_add_arr(d,root,"messages"), *sys=yyjson_mut_arr(d);
    ADD(msgs && sys);
    bool structured=c->client->claude_user!=NULL;
    const char *identity="You are Claude Code, Anthropic's official CLI for Claude.";
    if (structured) {
        val *part=yyjson_mut_arr_add_obj(d,sys);
        ADD(part && yyjson_mut_obj_add_str(d,part,"type","text") && yyjson_mut_obj_add_str(d,part,"text",identity));
    }
    for (size_t i=0;i<q->message_count;i++) {
        const chacha_message *m=q->messages+i;
        const char *role=m->role ? m->role : "", *text=m->content ? m->content : "";
        bool assistant=EQ(role,"assistant"), tool=EQ(role,"tool"), instruction=EQ(role,"system");
        if (instruction && c->client->claude_user && EQ(text,identity)) continue;
        bool image=m->image_base64 || m->image_url;
        bool marked=m->cache_breakpoint || m->cache_ttl;
        if (c->bedrock && (tool || m->tool_call_count || image || m->anthropic_content_json ||
            (marked && (instruction || !strstr(model,"anthropic."))))) REJECT("unsupported Bedrock message");
        if (image && !EQ(role,"user")) REJECT("images require user role");
        if (!assistant && !tool && !instruction && !EQ(role,"user")) REJECT("unsupported Anthropic role");
        if (!assistant && (m->tool_call_count || m->anthropic_content_json)) REJECT("assistant replay requires assistant role");
        if (m->anthropic_content_json) {
            val *parts=parse(d,m->anthropic_content_json,true);
            if (!parts) REJECT("expected nonempty Anthropic content array");
            val *msg=yyjson_mut_arr_add_obj(d,msgs);
            ADD(msg && yyjson_mut_obj_add_str(d,msg,"role",role) && yyjson_mut_obj_add_val(d,msg,"content",parts));
            continue;
        }
        if (!tool && !*text && !image && !m->tool_call_count) continue;
        val *parts=sys;
        if (!instruction) {
            val *msg=yyjson_mut_arr_add_obj(d,msgs);
            ADD(msg && yyjson_mut_obj_add_str(d,msg,"role",tool ? "user":role));
            parts=yyjson_mut_obj_add_arr(d,msg,"content");
            ADD(parts);
        } else {
            structured|=marked;
            if ((system.len && cc_append(c,&system,"\n",1,16777216)) ||
                cc_append(c,&system,text,strlen(text),16777216)) goto out;
        }
        if (tool || *text) {
            val *part=yyjson_mut_arr_add_obj(d,parts);
            ADD(part && yyjson_mut_obj_add_str(d,part,"type",tool ? "tool_result":"text"));
            ADD(yyjson_mut_obj_add_str(d,part,tool ? "content":"text",text));
            if (tool) {
                if (!m->tool_call_id || !*m->tool_call_id) REJECT("missing tool_call_id");
                ADD(yyjson_mut_obj_add_str(d,part,"tool_use_id",m->tool_call_id));
            }
            if (marked && !image) ADD(cache(d,part,m->cache_ttl));
        }
        if (image) {
            val *part=yyjson_mut_arr_add_obj(d,parts);
            ADD(part && yyjson_mut_obj_add_str(d,part,"type","image"));
            val *src=yyjson_mut_obj_add_obj(d,part,"source");
            ADD(src && yyjson_mut_obj_add_str(d,src,"type",m->image_url ? "url":"base64"));
            if (m->image_url) ADD(yyjson_mut_obj_add_str(d,src,"url",m->image_url));
            else {
                ADD(yyjson_mut_obj_add_str(d,src,"media_type",m->image_mime_type ? m->image_mime_type:"image/png"));
                ADD(yyjson_mut_obj_add_str(d,src,"data",m->image_base64));
            }
            if (marked) ADD(cache(d,part,m->cache_ttl));
        }
        if (m->tool_call_count && !m->tool_calls) REJECT("missing tool calls");
        for (size_t j=0;j<m->tool_call_count;j++) {
            const chacha_tool_call *t=m->tool_calls+j;
            if (!t->id || !*t->id || !t->name || !*t->name) REJECT("invalid tool call");
            val *input=parse(d,t->arguments && *t->arguments ? t->arguments:"{}",false);
            if (!input) REJECT("invalid tool input");
            val *part=yyjson_mut_arr_add_obj(d,parts);
            ADD(part && yyjson_mut_obj_add_str(d,part,"type","tool_use"));
            ADD(yyjson_mut_obj_add_str(d,part,"id",t->id) && yyjson_mut_obj_add_str(d,part,"name",t->name));
            ADD(yyjson_mut_obj_add_val(d,part,"input",input));
        }
    }
    if (!c->count && !yyjson_mut_arr_size(msgs)) REJECT("non-system message required");
    if (structured) ADD(yyjson_mut_obj_add_val(d,root,"system",sys));
    else if (system.len) ADD(yyjson_mut_obj_add_str(d,root,"system",system.data));
    if (q->tool_count) {
        val *tools=yyjson_mut_obj_add_arr(d,root,"tools");
        ADD(tools);
        for (size_t i=0;i<q->tool_count;i++) {
            const chacha_tool *t=q->tools+i;
            if (!t->name || !*t->name) REJECT("missing tool name");
            val *schema=parse(d,t->parameters_json ? t->parameters_json:"{\"type\":\"object\"}",false);
            if (!schema) REJECT("invalid tool schema");
            val *obj=yyjson_mut_arr_add_obj(d,tools);
            ADD(obj && yyjson_mut_obj_add_str(d,obj,"name",t->name));
            ADD(yyjson_mut_obj_add_val(d,obj,"input_schema",schema));
            if (t->description && *t->description) ADD(yyjson_mut_obj_add_str(d,obj,"description",t->description));
            if (t->cache_ttl) ADD(cache(d,obj,t->cache_ttl));
            if (t->strict) ADD(yyjson_mut_obj_add_bool(d,obj,"strict",*t->strict));
        }
    }
    if (o->raw_json) opts=yyjson_read(o->raw_json,strlen(o->raw_json),0);
    yyjson_val *raw=yyjson_doc_get_root(opts);
    if (o->raw_json && !yyjson_is_obj(raw)) REJECT("expected Anthropic options object");
    bool haiku=strstr(model,"haiku-5-5"), between=strstr(model,"sonnet-5-5");
    bool always=strstr(model,"opus-5-6") || strstr(model,"opus-5-5") || strstr(model,"sonnet-5-6") ||
        strstr(model,"fable-5-1") || strstr(model,"fable-5-2") || strstr(model,"mythos-5-1") || strstr(model,"mythos-5-2");
    bool summarize=haiku || between || strstr(model,"sonnet-5-6") || strstr(model,"opus-5") ||
        strstr(model,"opus-4-7") || strstr(model,"opus-4-8") || strstr(model,"fable-5") || strstr(model,"mythos-5");
    bool drop=summarize || strstr(model,"sonnet-5");
    bool mini=EQ(model,"minimax-m4") || EQ(model,"minimax-m4-highspeed") || EQ(model,"minimax-m3-1-flash");
    bool m3=EQ(model,"minimax-m3");
    bool adaptive=mini || drop || strstr(model,"opus-4-6") || strstr(model,"sonnet-4-6");
    yyjson_val *disable=yyjson_obj_get(raw,"disable_parallel_tool_use");
    if (q->tool_choice || (disable && q->tool_count)) {
        const char *choice=q->tool_choice ? q->tool_choice:"auto";
        bool forced=!EQ(choice,"auto") && !EQ(choice,"none");
        if (!*choice || ((mini || m3) && !EQ(choice,"auto")) || (forced && (always || between))) REJECT("unsupported Anthropic tool choice");
        val *v=yyjson_mut_obj_add_obj(d,root,"tool_choice");
        const char *kind=forced ? (EQ(choice,"required") ? "any":"tool"):choice;
        ADD(v && yyjson_mut_obj_add_str(d,v,"type",kind));
        if (EQ(kind,"tool")) ADD(yyjson_mut_obj_add_str(d,v,"name",choice));
        if (disable && q->tool_count && !EQ(kind,"none"))
            ADD(yyjson_mut_obj_add_bool(d,v,"disable_parallel_tool_use",yyjson_get_bool(disable)));
    }
    const char *mode=cc_string(raw,"thinking_type"), *eff=o->reasoning_effort;
    if (mini && EQ(mode,"disabled")) mode="";
    if (mini && eff && (EQ(eff,"none") || EQ(eff,"disabled"))) eff=NULL;
    if (m3 && eff) {
        if (!EQ(eff,"none") || EQ(mode,"adaptive")) REJECT("invalid MiniMax M3 effort");
        mode="disabled";
        eff=NULL;
    }
    if (*mode && !((EQ(mode,"adaptive") && (always || between || haiku || m3 || mini)) ||
        (EQ(mode,"disabled") && (haiku || m3)) || (EQ(mode,"between_tools") && between)))
        REJECT("unsupported thinking_type");
    if (eff) {
        bool extra=EQ(eff,"xhigh") || EQ(eff,"max");
        if ((!adaptive && !strstr(model,"opus-4-5")) ||
            ((mini || haiku || between || always) && !extra && !EQ(eff,"low") && !EQ(eff,"medium") && !EQ(eff,"high")) ||
            (extra && *mode && !EQ(mode,"adaptive"))) REJECT("unsupported reasoning effort");
        val *config=yyjson_mut_obj_add_obj(d,root,"output_config");
        ADD(config && yyjson_mut_obj_add_str(d,config,"effort",eff));
    }
    if (o->reasoning_budget) {
        if (adaptive || m3 || *o->reasoning_budget<1024) REJECT("invalid Anthropic reasoning budget");
        mode="enabled";
    } else if (!*mode && adaptive && o->reasoning_details) mode="adaptive";
    if (*mode) {
        val *thinking=yyjson_mut_obj_add_obj(d,root,"thinking");
        ADD(thinking && yyjson_mut_obj_add_str(d,thinking,"type",mode));
        if (o->reasoning_budget) ADD(yyjson_mut_obj_add_int(d,thinking,"budget_tokens",*o->reasoning_budget));
        if (summarize && o->reasoning_details && EQ(mode,"adaptive"))
            ADD(yyjson_mut_obj_add_str(d,thinking,"display","summarized"));
    }
    if (c->bedrock) {
        ADD(yyjson_mut_obj_add_int(d,root,"max_tokens",o->max_tokens ? *o->max_tokens:10000));
        int64_t k=yyjson_get_sint(yyjson_obj_get(raw,"top_k"));
        if (!drop && k>0) ADD(yyjson_mut_obj_add_int(d,root,"top_k",k));
    } else if (!c->count) {
        ADD(yyjson_mut_obj_add_int(d,root,"max_tokens",o->max_tokens ? *o->max_tokens:8192));
        if (q->on_stream) ADD(yyjson_mut_obj_add_bool(d,root,"stream",true));
        if (!drop) {
            if (o->temperature) ADD(yyjson_mut_obj_add_real(d,root,"temperature",*o->temperature));
            if (o->top_p) ADD(yyjson_mut_obj_add_real(d,root,"top_p",*o->top_p));
            int64_t k=yyjson_get_sint(yyjson_obj_get(raw,"top_k"));
            if (k>0) ADD(yyjson_mut_obj_add_int(d,root,"top_k",k));
        }
        const char *user=cc_string(raw,"user_id");
        if (!*user) user=cc_string(yyjson_obj_get(raw,"metadata"),"user_id");
        if (c->client->claude_user) user=c->client->claude_user;
        if (*user) {
            val *meta=yyjson_mut_obj_add_obj(d,root,"metadata");
            ADD(meta && yyjson_mut_obj_add_str(d,meta,"user_id",user));
        }
        if (o->stop_count) {
            val *stop=yyjson_mut_obj_add_arr(d,root,"stop_sequences");
            ADD(stop);
            for (size_t i=0;i<o->stop_count;i++) {
                if (!o->stop[i]) REJECT("missing stop sequence");
                ADD(yyjson_mut_arr_add_str(d,stop,o->stop[i]));
            }
        }
    }
    data=yyjson_mut_write(d,0,len);
    if (!data) REJECT("invalid Anthropic payload");
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"Anthropic request allocation failed");
out:
    free(system.data);
    free(model);
    yyjson_doc_free(opts);
    yyjson_mut_doc_free(d);
    return data;
}

static int usage(call *c,yyjson_val *obj) {
    if (!obj || yyjson_is_null(obj)) return 0;
    if (!yyjson_is_obj(obj)) return cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic usage");
    chacha_usage *u=&c->result->usage;
    const char *keys[]={"input_tokens","output_tokens","cache_read_input_tokens","cache_creation_input_tokens"};
    uint64_t *fields[]={&u->prompt_tokens,&u->completion_tokens,&u->cached_tokens,&u->cache_write_tokens};
    u->present=true;
    for (int i=0;i<4;i++) {
        yyjson_val *v=yyjson_obj_get(obj,keys[i]);
        if (c->bedrock && i==3 && !yyjson_get_uint(v)) v=yyjson_obj_get(obj,"cache_write_input_tokens");
        if (!v || yyjson_is_null(v)) continue;
        if (!yyjson_is_uint(v) || yyjson_get_uint(v)>UINT64_MAX/4)
            return cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic token count");
        if (yyjson_get_uint(v)) *fields[i]=yyjson_get_uint(v);
    }
    return 0;
}

static int finish_reason(call *c,chacha_choice *ch,const char *reason) {
    if (!*reason) return 0;
    const char *s=NULL;
    if (EQ(reason,"end_turn") || EQ(reason,"stop_sequence")) s="stop";
    if (EQ(reason,"max_tokens") || EQ(reason,"model_context_window_exceeded")) s="length";
    if (EQ(reason,"tool_use")) s="tool_calls";
    if (EQ(reason,"refusal")) s="content_filter";
    if (!s) return cc_fail(c,CHACHA_PROTOCOL,"unsupported Anthropic stop_reason");
    return cc_save(&ch->finish_reason,s,false) ? 0 : cc_fail(c,CHACHA_MEMORY,"finish allocation failed");
}

static const char *field(val *item,const char *key) {
    const char *s=yyjson_mut_get_str(yyjson_mut_obj_get(item,key));
    return s ? s:"";
}

static int result(call *c,chacha_choice *ch) {
    val *blocks=yyjson_mut_doc_get_root(c->blocks), *item;
    size_t i,n;
    buffer text={0};
    bool stream=c->req->on_stream!=NULL;
    yyjson_mut_arr_foreach(blocks,i,n,item) {
        const char *kind=field(item,"type");
        if (EQ(kind,"text")) {
            if (!yyjson_mut_is_str(yyjson_mut_obj_get(item,"text"))) {
                cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic text");
                goto fail;
            }
            const char *s=field(item,"text");
            if (!stream && !s[strspn(s," \r\t\n")]) continue;
            if ((!stream && !c->bedrock && text.len && cc_append(c,&text,"\n",1,16777216)) ||
                cc_append(c,&text,s,yyjson_mut_get_len(yyjson_mut_obj_get(item,"text")),16777216)) goto fail;
        } else if (EQ(kind,"thinking") && c->req->options.reasoning_details) {
            ADD(cc_save(&ch->reasoning_content,field(item,"thinking"),true));
        } else if (EQ(kind,"redacted_thinking") && c->req->options.reasoning_details) {
            ADD(cc_save(&ch->encrypted_content,field(item,"data"),true));
        } else if (EQ(kind,"tool_use")) {
            chacha_tool_call *t=cc_tool(c,ch,i);
            if (!t) goto fail;
            ADD(cc_save(&t->id,field(item,"id"),false) && cc_save(&t->name,field(item,"name"),false));
            val *input=yyjson_mut_obj_get(item,"input");
            if (c->partial_tool && yyjson_mut_is_str(input) && ch->finish_reason && EQ(ch->finish_reason,"length")) {
                t->arguments=strdup(yyjson_mut_get_str(input));
                ADD(t->arguments);
                continue;
            }
            if (input && !yyjson_mut_is_obj(input)) {
                cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic tool input");
                goto fail;
            }
            t->arguments=input ? yyjson_mut_val_write(input,0,NULL):strdup("{}");
            ADD(t->arguments);
        }
    }
    if (!c->partial_tool && yyjson_mut_arr_size(blocks)) {
        c->result->anthropic_content_json=yyjson_mut_write(c->blocks,0,NULL);
        ADD(c->result->anthropic_content_json);
    }
    ch->text=text.data;
    ch->text_len=text.len;
    chacha_usage *u=&c->result->usage;
    u->prompt_tokens+=u->cached_tokens+u->cache_write_tokens;
    u->total_tokens=u->prompt_tokens+u->completion_tokens;
    c->done=true;
    return 0;
memory:
    cc_fail(c,CHACHA_MEMORY,"Anthropic result allocation failed");
fail:
    free(text.data);
    return -1;
}

// Keep the initial block (including unknown fields) and patch its streamed fields once.
static int block_event(call *c,yyjson_val *obj,const char *type) {
    yyjson_mut_doc *d=c->blocks;
    val *blocks=yyjson_mut_doc_get_root(d), *item=yyjson_mut_arr_get_last(blocks);
    yyjson_val *idx=yyjson_obj_get(obj,"index");
    if (!yyjson_is_uint(idx)) goto invalid;
    size_t i=yyjson_get_uint(idx);
    chacha_event ev={.raw=c->raw};
    chacha_tool_call tool={.index=i};
    if (EQ(type,"content_block_start")) {
        yyjson_val *src=yyjson_obj_get(obj,"content_block");
        if (c->block_open || !yyjson_is_obj(src)) goto invalid;
        item=yyjson_val_mut_copy(d,src);
        ADD(item && yyjson_mut_arr_append(blocks,item));
        c->block_open=true;
        c->block_index=i;
        const char *kind=field(item,"type");
        if (EQ(kind,"tool_use")) {
            tool.id=field(item,"id");
            tool.name=field(item,"name");
            tool.arguments="";
            ev.tool_delta=&tool;
        } else if (EQ(kind,"text") || EQ(kind,"thinking")) {
            const char *signature=field(item,"signature");
            if (*signature && cc_append(c,&c->signature,signature,strlen(signature),16777216)) return -1;
            const char *s=field(item,kind);
            if (cc_append(c,&c->delta,s,strlen(s),16777216)) return -1;
            if (EQ(kind,"text")) { ev.text=s; ev.text_len=strlen(s); }
            else if (c->req->options.reasoning_details && *s) ev.reasoning_delta=s;
        }
    } else if (!c->block_open || c->block_index!=i) goto invalid;
    else if (EQ(type,"content_block_delta")) {
        yyjson_val *delta=yyjson_obj_get(obj,"delta");
        const char *kind=cc_string(delta,"type"), *key=NULL;
        buffer *dst=&c->delta;
        if (EQ(kind,"text_delta")) key="text";
        else if (EQ(kind,"thinking_delta")) key="thinking";
        else if (EQ(kind,"signature_delta")) { key="signature"; dst=&c->signature; }
        else if (EQ(kind,"input_json_delta")) key="partial_json";
        else return 0;
        const char *block=field(item,"type");
        const char *expected=EQ(key,"partial_json") ? "tool_use":EQ(key,"signature") ? "thinking":key;
        if (!EQ(block,expected)) goto invalid;
        yyjson_val *v=yyjson_obj_get(delta,key);
        const char *s=yyjson_get_str(v);
        if (!s || strlen(s)!=yyjson_get_len(v)) goto invalid;
        if (cc_append(c,dst,s,strlen(s),16777216)) return -1;
        if (EQ(key,"text")) { ev.text=s; ev.text_len=strlen(s); }
        else if (EQ(key,"thinking") && c->req->options.reasoning_details) ev.reasoning_delta=s;
        else if (EQ(key,"partial_json")) {
            tool.id=field(item,"id");
            tool.name=field(item,"name");
            tool.arguments=s;
            ev.tool_delta=&tool;
        }
    } else {
        const char *kind=field(item,"type");
        if (c->delta.len) {
            bool tool_use=EQ(kind,"tool_use");
            val *v=tool_use ? parse(d,c->delta.data,false):yyjson_mut_strncpy(d,c->delta.data,c->delta.len);
            // A token limit may cut a tool argument mid-JSON. Wait for stop_reason.
            if (!v && tool_use) {
                c->partial_tool=true;
                v=yyjson_mut_strcpy(d,c->delta.data);
            }
            ADD(v);
            ADD(yyjson_mut_obj_put(item,yyjson_mut_str(d,tool_use ? "input":kind),v));
        }
        if (c->signature.len) {
            ADD(yyjson_mut_obj_put(item,yyjson_mut_str(d,"signature"),yyjson_mut_strcpy(d,c->signature.data)));
        }
        c->delta.len=c->signature.len=0;
        c->block_open=false;
    }
    return cc_emit(c,ev);
invalid:
    return cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic content block");
memory:
    return cc_fail(c,CHACHA_MEMORY,"Anthropic block allocation failed");
}

int cc_anthropic(call *c,yyjson_val *obj) {
    if (!yyjson_is_obj(obj)) return cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic event");
    const char *type=cc_string(obj,"type");
    bool stream=c->req->on_stream!=NULL;
    if (EQ(c->event_type,"error") || EQ(type,"error") || yyjson_is_obj(yyjson_obj_get(obj,"error"))) {
        const char *msg=cc_string(yyjson_obj_get(obj,"error"),"message");
        return cc_fail(c,CHACHA_PROTOCOL,*msg ? msg:"Anthropic error");
    }
    if (*c->event_type) type=c->event_type;
    chacha_choice *ch=cc_choice(c->result,0);
    ADD(ch);
    if (!stream || EQ(type,"message_start")) {
        yyjson_val *message=stream ? yyjson_obj_get(obj,"message"):obj;
        yyjson_val *content=yyjson_obj_get(message,"content");
        if (c->blocks || !yyjson_is_obj(message) || (!stream && !yyjson_is_arr(content)))
            return cc_fail(c,CHACHA_PROTOCOL,"invalid Anthropic message");
        c->blocks=yyjson_mut_doc_new(NULL);
        ADD(c->blocks);
        val *blocks=stream ? yyjson_mut_arr(c->blocks):yyjson_val_mut_copy(c->blocks,content);
        ADD(blocks);
        yyjson_mut_doc_set_root(c->blocks,blocks);
        const char *id=cc_string(message,"id"), *model=cc_string(message,"model");
        if (*id) ADD((c->result->id=strdup(id)));
        if (*model) ADD((c->result->model=strdup(model)));
        if (usage(c,yyjson_obj_get(message,"usage"))) return -1;
        if (!stream) {
            if (finish_reason(c,ch,cc_string(obj,"stop_reason"))) return -1;
            return result(c,ch);
        }
    } else if (EQ(type,"ping")) return 0;
    else if (!c->blocks) return cc_fail(c,CHACHA_PROTOCOL,"missing message_start");
    else if (EQ(type,"content_block_start") || EQ(type,"content_block_delta") || EQ(type,"content_block_stop"))
        return block_event(c,obj,type);
    else if (EQ(type,"message_delta")) {
        if (usage(c,yyjson_obj_get(obj,"usage")) ||
            finish_reason(c,ch,cc_string(yyjson_obj_get(obj,"delta"),"stop_reason"))) return -1;
    } else if (EQ(type,"message_stop")) {
        if (c->block_open) return cc_fail(c,CHACHA_PROTOCOL,"unfinished Anthropic content block");
        return result(c,ch);
    }
    return cc_emit(c,(chacha_event){.raw=c->raw});
memory:
    return cc_fail(c,CHACHA_MEMORY,"Anthropic message allocation failed");
}
