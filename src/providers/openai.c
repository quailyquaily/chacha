#include "openai_internal.h"
#include <strings.h>
#include <ctype.h>

int cc_emit(call *c, chacha_event ev) {
    if (cc_check(c)) return -1;
    int rc = c->req->on_stream(c->req->context, &ev);
    if (!rc) return 0;
    c->err->callback_code = rc;
    return cc_fail(c, CHACHA_CALLBACK, "stream callback stopped");
}

static bool present(yyjson_val *v) {
    return v && !yyjson_is_null(v);
}


void cc_free_choices(chacha_result *r) {
    for (size_t i=0;i<r->choice_count;++i) {
        chacha_choice *ch=r->choices+i;
        free((void *)ch->text);
        free((void *)ch->finish_reason);
        free((void *)ch->reasoning_content);
        free((void *)ch->reasoning_summary);
        free((void *)ch->encrypted_content);
        free((void *)ch->refusal);
        for (size_t j=0;j<ch->tool_call_count;++j) {
            chacha_tool_call *t=ch->tool_calls+j;
            free((void *)t->id);
            free((void *)t->name);
            free((void *)t->arguments);
            free((void *)t->thought_signature);
        }
        free(ch->tool_calls);
    }
    if (r->choice_count>1) free(r->text);
    free(r->choices);
    if (!r->choice_count) free(r->text);
}

const char *cc_string(yyjson_val *obj, const char *key) {
    const char *v=yyjson_get_str(yyjson_obj_get(obj,key));
    return v ? v : "";
}

bool cc_save(const char **dst, const char *s, bool append) {
    if (!*s) return true;
    size_t n=append && *dst ? strlen(*dst) : 0;
    size_t len=strlen(s);
    char *p=realloc((void *)*dst,n+len+1);
    if (!p) return false;
    memcpy(p+n,s,len+1);
    *dst=p;
    return true;
}

static bool index_of(yyjson_val *obj, size_t fallback, size_t *out) {
    yyjson_val *v=yyjson_obj_get(obj,"index");
    if (!v) { *out=fallback; return true; }
    if (!yyjson_is_int(v) || (yyjson_is_uint(v) && yyjson_get_uint(v)>INT32_MAX)) return false;
    int64_t i=yyjson_get_sint(v);
    *out=i<0 ? 0 : (size_t)i;
    return true;
}

// Keep sparse indexes compact. A peer-supplied index is never an allocation size.
chacha_choice *cc_choice(chacha_result *r, size_t index) {
    size_t pos=0;
    while (pos<r->choice_count && r->choices[pos].index<index) ++pos;
    if (pos<r->choice_count && r->choices[pos].index==index) return r->choices+pos;
    chacha_choice *p=realloc(r->choices,(r->choice_count+1)*sizeof(*p));
    if (!p) return NULL;
    r->choices=p;
    memmove(p+pos+1,p+pos,(r->choice_count-pos)*sizeof(*p));
    p[pos]=(chacha_choice){.index=index};
    ++r->choice_count;
    return p+pos;
}

chacha_tool_call *cc_tool(call *c, chacha_choice *ch, size_t index) {
    size_t pos=0;
    while (pos<ch->tool_call_count && ch->tool_calls[pos].index<index) ++pos;
    if (pos==ch->tool_call_count || ch->tool_calls[pos].index!=index) {
        if (ch->tool_call_count>=256) { cc_fail(c,CHACHA_PROTOCOL,"too many tool calls"); return NULL; }
        chacha_tool_call *p=realloc(ch->tool_calls,(ch->tool_call_count+1)*sizeof(*p));
        if (!p) { cc_fail(c,CHACHA_MEMORY,"tool allocation failed"); return NULL; }
        ch->tool_calls=p;
        memmove(p+pos+1,p+pos,(ch->tool_call_count-pos)*sizeof(*p));
        p[pos]=(chacha_tool_call){.index=index};
        ++ch->tool_call_count;
    }
    return ch->tool_calls+pos;
}

static int tool_delta(call *c, chacha_choice *ch, yyjson_val *v, size_t fallback) {
    size_t index;
    if (!yyjson_is_obj(v) || !yyjson_obj_size(v) || !index_of(v,fallback,&index))
        return cc_fail(c,CHACHA_PROTOCOL,"invalid tool index");
    const char *type=cc_string(v,"type");
    if (*type && strcmp(type,"function")) return cc_fail(c,CHACHA_UNSUPPORTED,"unsupported tool type");
    chacha_tool_call *t=cc_tool(c,ch,index);
    if (!t) return -1;
    yyjson_val *fn=yyjson_obj_get(v,"function");
    yyjson_val *google=yyjson_obj_get(yyjson_obj_get(v,"extra_content"),"google");
    const char *name=cc_string(fn,"name"), *args=cc_string(fn,"arguments"), *id=cc_string(v,"id");
    const char *signature=cc_string(google,"thought_signature");
    if (t->name && !strncmp(name,t->name,strlen(t->name))) name+=strlen(t->name);
    if (!cc_save(&t->id,id,false) || !cc_save(&t->name,name,true) || !cc_save(&t->arguments,args,true) ||
        !cc_save(&t->thought_signature,signature,false)) return cc_fail(c,CHACHA_MEMORY,"tool delta allocation failed");
    if (c->req->on_stream && !ch->index) {
        chacha_tool_call delta={index,id,name,args,signature};
        return cc_emit(c,(chacha_event){.tool_delta=&delta,.raw=c->raw});
    }
    return 0;
}

static int decode_choice(call *c, yyjson_val *choice, size_t fallback) {
    bool stream=c->req->on_stream!=NULL;
    size_t index;
    if (!yyjson_is_obj(choice) || !index_of(choice,fallback,&index) || index>=128)
        return cc_fail(c,CHACHA_PROTOCOL,"invalid choice index");
    chacha_choice *ch=cc_choice(c->result,index);
    if (!ch) return cc_fail(c,CHACHA_MEMORY,"choice allocation failed");
    yyjson_val *finish=yyjson_obj_get(choice,"finish_reason");
    if (present(finish) && (!yyjson_is_str(finish) || strlen(yyjson_get_str(finish))!=yyjson_get_len(finish)))
        return cc_fail(c,CHACHA_PROTOCOL,"invalid finish_reason");
    if (!cc_save(&ch->finish_reason,cc_string(choice,"finish_reason"),false)) goto memory;
    yyjson_val *msg=yyjson_obj_get(choice,stream?"delta":"message");
    if (stream && !present(msg) && ch->finish_reason) return 0;
    if (!yyjson_is_obj(msg)) return cc_fail(c,CHACHA_PROTOCOL,"missing message or delta");
    if (present(yyjson_obj_get(msg,"audio")) || present(yyjson_obj_get(msg,"function_call")))
        return cc_fail(c,CHACHA_UNSUPPORTED,"unsupported audio or legacy function_call");
    const char *reason=cc_string(msg,"reasoning_content");
    if (!cc_save(&ch->reasoning_content,reason,true) ||
        !cc_save(&ch->encrypted_content,cc_string(msg,"encrypted_content"),false) ||
        !cc_save(&ch->refusal,cc_string(msg,"refusal"),true)) goto memory;
    if (stream && !index && *reason && c->req->options.reasoning_details &&
        cc_emit(c,(chacha_event){.reasoning_delta=reason,.raw=c->raw})) return -1;
    yyjson_val *value=yyjson_obj_get(msg,"content");
    if (present(value) && !yyjson_is_str(value)) return cc_fail(c,CHACHA_UNSUPPORTED,"expected text content");
    if (yyjson_is_str(value)) {
        buffer b={(char *)ch->text,ch->text_len,c->text_cap[index]};
        const char *text=yyjson_get_str(value);
        size_t len=yyjson_get_len(value);
        if (cc_append(c,&b,text,len,16*1024*1024)) return -1;
        ch->text=b.data;
        ch->text_len=b.len;
        c->text_cap[index]=b.cap;
        if (stream && !index && len && cc_emit(c,(chacha_event){.text=text,.text_len=len,.raw=c->raw})) return -1;
    }
    yyjson_val *tools=yyjson_obj_get(msg,"tool_calls");
    if (present(tools) && !yyjson_is_arr(tools)) return cc_fail(c,CHACHA_PROTOCOL,"invalid tool calls");
    size_t i,n;
    yyjson_val *tool;
    yyjson_arr_foreach(tools,i,n,tool) if (tool_delta(c,ch,tool,stream ? 0 : i)) return -1;
    return 0;
memory:
    return cc_fail(c,CHACHA_MEMORY,"choice data allocation failed");
}

static int decode(call *c, yyjson_val *obj) {
    if (!yyjson_is_obj(obj) || present(yyjson_obj_get(obj,"error")))
        return cc_fail(c,CHACHA_PROTOCOL,"invalid completion or upstream error");
    chacha_result *r=c->result;
    const char *id=cc_string(obj,"id");
    if (*id && !r->id && !(r->id=strdup(id))) return cc_fail(c,CHACHA_MEMORY,"id allocation failed");
    const char *model=cc_string(obj,"model"), *tier=cc_string(obj,"service_tier");
    if (*model && !r->model && !(r->model=strdup(model))) return cc_fail(c,CHACHA_MEMORY,"model allocation failed");
    if (!strcmp(c->provider,"ark") && *tier && strcasecmp(tier,"auto") && strcasecmp(tier,"default")) c->unpriced=true;
    yyjson_val *usage=yyjson_obj_get(obj,"usage");
    if (present(usage)) {
        yyjson_val *details=yyjson_obj_get(usage,"prompt_tokens_details");
        yyjson_val *hit=yyjson_obj_get(details,"cached_tokens");
        if (!present(hit)) hit=yyjson_obj_get(usage,"cached_tokens");
        yyjson_val *fields[]={yyjson_obj_get(usage,"prompt_tokens"),yyjson_obj_get(usage,"completion_tokens"),
            yyjson_obj_get(usage,"total_tokens"),hit,yyjson_obj_get(details,"cache_write_tokens")};
        if (!yyjson_is_obj(usage)) return cc_fail(c,CHACHA_PROTOCOL,"invalid usage");
        for (size_t i=0;i<5;i++) if (present(fields[i]) && !yyjson_is_uint(fields[i]))
            return cc_fail(c,CHACHA_PROTOCOL,"invalid token count");
        r->usage=(chacha_usage){.present=true,.prompt_tokens=yyjson_get_uint(fields[0]),
            .completion_tokens=yyjson_get_uint(fields[1]),.total_tokens=yyjson_get_uint(fields[2]),
            .cached_tokens=yyjson_get_uint(fields[3]),.cache_write_tokens=yyjson_get_uint(fields[4])};
    }
    yyjson_val *choices=yyjson_obj_get(obj,"choices"), *choice;
    if (!yyjson_is_arr(choices) || (!yyjson_arr_size(choices) && (!c->req->on_stream || !present(usage))))
        return cc_fail(c,CHACHA_PROTOCOL,"missing choices");
    size_t i,n;
    yyjson_arr_foreach(choices,i,n,choice) if (decode_choice(c,choice,c->req->on_stream ? 0 : i)) return -1;
    return 0;
}

int cc_parse(call *c, buffer *b) {
    if (!b->len) return cc_fail(c,CHACHA_PROTOCOL,"empty JSON response");
    yyjson_read_err err;
    yyjson_doc *doc=yyjson_read_opts(b->data,b->len,0,NULL,&err);
    if (!doc) return cc_fail(c,err.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION ?
                             CHACHA_MEMORY : CHACHA_PROTOCOL,"invalid response JSON");
    chacha_result *r=c->result;
    if (!c->count && !c->req->options.discard_raw) {
        if (r->raw_count==c->raw_cap) {
            size_t cap=c->raw_cap ? c->raw_cap*2 : 8;
            char **p=realloc(r->raw,cap*sizeof(*p));
            if (!p) goto memory;
            r->raw=p;
            c->raw_cap=cap;
        }
        r->raw[r->raw_count]=strndup(b->data,b->len);
        if (!r->raw[r->raw_count]) goto memory;
        c->raw=r->raw[r->raw_count++];
    }
    yyjson_val *root=yyjson_doc_get_root(doc);
    int rc=0;
    if (c->count) {
        yyjson_val *v=yyjson_obj_get(root,c->gemini ? "totalTokens":c->bedrock ? "inputTokens":"input_tokens");
        if (!yyjson_is_uint(v) || yyjson_get_uint(v)>INT64_MAX)
            rc=cc_fail(c,CHACHA_PROTOCOL,"missing or invalid input_tokens");
        else *c->count=yyjson_get_uint(v);
    } else if (c->anthropic) rc=cc_anthropic(c,root);
    else if (c->gemini) rc=cc_gemini(c,root);
    else if (c->cloudflare) rc=cc_cloudflare(c,root);
    else if (c->responses) rc=cc_response(c,root);
    else rc=decode(c,root);
    yyjson_doc_free(doc);
    return rc;
memory:
    yyjson_doc_free(doc);
    return cc_fail(c,CHACHA_MEMORY,"raw response allocation failed");
}

static int sse_line(call *c) {
    buffer *line = &c->line, *ev = &c->event;
    size_t n = line->len;
    line->len = 0;
    if (n && memchr(line->data, 0, n)) return cc_fail(c, CHACHA_PROTOCOL, "NUL in SSE line");
    if (n && line->data[n-1] == '\r') --n;
    if (n) {
        if (c->anthropic && n>=6 && !memcmp(line->data,"event:",6)) {
            size_t start=6+(n>6 && line->data[6]==' ');
            if (n-start>=sizeof(c->event_type)) return cc_fail(c,CHACHA_PROTOCOL,"event name too long");
            memcpy(c->event_type,line->data+start,n-start);
            c->event_type[n-start]=0;
            return 0;
        }
        if (n < 5 || memcmp(line->data, "data:", 5)) return 0;
        size_t start = 5 + (n > 5 && line->data[5] == ' ');
        if (ev->len && cc_append(c, ev, "\n", 1, 1024*1024)) return -1;
        return cc_append(c, ev, line->data+start, n-start, 1024*1024);
    }
    if (!ev->len) { c->event_type[0]=0; return 0; }
    size_t begin = 0;
    while (begin < ev->len && strchr(" \t\r\n", ev->data[begin])) ++begin;
    while (ev->len > begin && strchr(" \t\r\n", ev->data[ev->len-1])) --ev->len;
    if (ev->len - begin == 6 && !memcmp(ev->data+begin, "[DONE]", 6)) {
        if (c->anthropic) return cc_fail(c,CHACHA_PROTOCOL,"missing message_stop");
        if (c->responses) return cc_fail(c,CHACHA_PROTOCOL,"missing response.completed");
        ev->len=0;
        if (!c->gemini) c->done = true;
        return cc_finish(c);
    }
    int rc = begin == ev->len ? 0 : cc_parse(c, ev);
    c->event_type[0]=0;
    ev->len = 0;
    if (!rc && (c->responses || c->anthropic) && c->done) return cc_finish(c);
    return rc;
}

int cc_body(call *c, const char *data, size_t n) {
    int status = c->err->http_status;
    if (status < 200 || status >= 300) {
        size_t room = 4096 - c->json.len;
        return cc_append(c, &c->json, data, room < n ? room : n, 4096);
    }
    if (!c->req->on_stream && !c->event_stream) return cc_append(c, &c->json, data, n, 16*1024*1024);
    if (c->bedrock) return cc_bedrock_stream(c,data,n);
    while (n) {
        const char *nl = memchr(data, '\n', n);
        size_t count = nl ? (size_t)(nl-data) : n;
        if (cc_append(c, &c->line, data, count, 1024*1024)) return -1;
        if (!nl) break;
        int rc = sse_line(c);
        if (rc) return rc;
        data = nl + 1;
        n -= count + 1;
    }
    return 0;
}

static void normalize_json(chacha_choice *ch) {
    char *text=(char *)ch->text;
    size_t i=0, end=ch->text_len;
    while (i<end && isspace((unsigned char)text[i])) i++;
    while (end>i && isspace((unsigned char)text[end-1])) end--;
    if (end-i>6 && !memcmp(text+i,"```",3) && !memcmp(text+end-3,"```",3)) {
        i+=3;
        end-=3;
        while (i<end && (text[i]==' ' || text[i]=='\t')) i++;
        if (end-i>=4 && !strncasecmp(text+i,"json",4)) i+=4;
        while (i<end && (text[i]==' ' || text[i]=='\t' || text[i]=='\r')) i++;
        if (i==end || text[i]!='\n') return;
        while (i<end && isspace((unsigned char)text[i])) i++;
        while (end>i && isspace((unsigned char)text[end-1])) end--;
    }
    if ((!i && end==ch->text_len) || end<=i || (text[i]!='{' && text[i]!='[')) return;
    yyjson_doc *doc=yyjson_read(text+i,end-i,0);
    if (doc) {
        memmove(text,text+i,end-i);
        text[end-i]=0;
        ch->text_len=end-i;
        yyjson_doc_free(doc);
    }
}

int cc_finish(call *c) {
    int status = c->err->http_status;
    if (status < 200 || status >= 300) {
        yyjson_doc *doc = yyjson_read(c->json.data, c->json.len, 0);
        yyjson_val *error = yyjson_obj_get(yyjson_doc_get_root(doc), "error");
        const char *msg = yyjson_get_str(yyjson_obj_get(error, "message"));
        bool unsupported=c->count && (status==405 || status==501);
        if (c->bedrock) {
            msg=yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc),"message"));
            if (c->count && status==400 && msg) {
                char lower[512];
                snprintf(lower,sizeof(lower),"%s",msg);
                for (char *s=lower;*s;s++) *s=tolower((unsigned char)*s);
                unsupported=strstr(lower,"count") && (strstr(lower,"not support") || strstr(lower,"unsupported"));
            }
        }
        cc_fail(c,unsupported ? CHACHA_UNSUPPORTED:CHACHA_HTTP,msg ? msg:"HTTP request failed");
        yyjson_doc_free(doc);
        return -1;
    }
    chacha_result *r=c->result;
    if (c->models) return cc_models(c);
    if (!c->req->on_stream && !c->event_stream) {
        if (cc_parse(c,&c->json)) return -1;
        if (c->count) return 1;
    } else if (c->anthropic && !c->done) {
        return cc_fail(c,CHACHA_PROTOCOL,"missing message_stop");
    } else if (c->responses && !c->done) {
        return cc_fail(c,CHACHA_PROTOCOL,"missing response.completed");
    } else if (!c->done) {
        if (c->line.len || c->event.len || !r->choice_count)
            return cc_fail(c,CHACHA_PROTOCOL,"incomplete event stream");
        for (size_t i=0;i<r->choice_count;i++) if (!r->choices[i].finish_reason)
            return cc_fail(c,CHACHA_PROTOCOL,"unfinished choice");
    }
    if (c->gemini) r->usage.completion_tokens+=c->thoughts;
    for (size_t i=0;i<r->choice_count;i++) {
        chacha_choice *ch=r->choices+i;
        if (!ch->text && !(ch->text=strdup(""))) return cc_fail(c,CHACHA_MEMORY,"text allocation failed");
        if (!c->responses && !c->anthropic && !c->gemini && !c->cloudflare) normalize_json(ch);
        if ((ch->refusal && (!c->responses || ch->finish_reason)) || (ch->finish_reason && !strcmp(ch->finish_reason,"function_call"))) {
            if (!cc_save(&ch->finish_reason,ch->refusal ? "content_filter":"tool_calls",false))
                return cc_fail(c,CHACHA_MEMORY,"finish allocation failed");
        }
        if (!i || (ch->finish_reason && !strcmp(ch->finish_reason,"content_filter")))
            r->finish_reason=(char *)ch->finish_reason;
        for (size_t j=0;j<ch->tool_call_count;j++) {
            chacha_tool_call *t=ch->tool_calls+j;
            if (!t->name || !t->id) return cc_fail(c,CHACHA_PROTOCOL,"incomplete function call");
            if (!t->arguments && !(t->arguments=strdup(""))) return cc_fail(c,CHACHA_MEMORY,"arguments allocation failed");
        }
    }
    if (r->choice_count==1) {
        r->text=(char *)r->choices[0].text;
        r->text_len=r->choices[0].text_len;
    } else {
        for (size_t i=0;i<r->choice_count;i++) r->text_len+=r->choices[i].text_len;
        r->text=malloc(r->text_len+1);
        if (!r->text) return cc_fail(c,CHACHA_MEMORY,"text allocation failed");
        size_t pos=0;
        for (size_t i=0;i<r->choice_count;i++) {
            memcpy(r->text+pos,r->choices[i].text,r->choices[i].text_len);
            pos+=r->choices[i].text_len;
        }
        r->text[pos]=0;
    }
    const char *provider=c->req->options.inference_provider;
    if (!provider || !*provider) {
        if (!strcmp(c->provider,"deepseek_cn")) provider=c->provider;
        const char *host=c->client->host;
        const char *suffixes[]={"minimaxi.com","minimax.cn","minimax.chat"};
        for (size_t i=0;i<3;++i) {
            size_t n=strlen(host), k=strlen(suffixes[i]);
            if (n>=k && (n==k || host[n-k-1]=='.') && !strcasecmp(host+n-k,suffixes[i])) provider="minimax_cn";
        }
    }
    if (!c->unpriced) chacha_estimate(provider,r->model ? r->model : c->req->model,&r->usage);
    if (c->prefix) cc_merge_usage(&r->usage,c->prefix);
    if (!c->req->on_stream) return 1;
    chacha_event ev={.done=true,.finish_reason=r->finish_reason,.usage=r->usage};
    return cc_emit(c,ev) ? -1 : 1;
}
