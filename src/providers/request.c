#include "openai_internal.h"
#include <ctype.h>
#include <strings.h>

typedef yyjson_mut_val val;
typedef yyjson_mut_doc doc;
#define EQ(a,b) (!strcmp((a),(b)))
#define ADD(expr) do { if (!(expr)) goto memory; } while (0)
#define REJECT(reason) do { cc_fail(c, CHACHA_CONFIG, reason); goto out; } while (0)

static bool family(const char *model, const char *base) {
    size_t n = strlen(base);
    return !strncmp(model, base, n) && (!model[n] || model[n]=='-');
}

static char *trim(char *s, bool lower) {
    while (isspace((unsigned char)*s)) ++s;
    size_t len = strlen(s);
    while (len && isspace((unsigned char)s[len-1])) s[--len] = 0;
    if (lower) for (size_t i=0; i<len; ++i) s[i]=tolower((unsigned char)s[i]);
    return s;
}

static bool in(const char *s, const char *const *list) {
    for (; *list; ++list) if (EQ(s,*list)) return true;
    return false;
}

static bool normalize(doc *d, val *node, unsigned depth, bool strict) {
    if (depth > 64) return false;
    size_t i, n;
    val *k, *v;
    if (yyjson_mut_is_arr(node)) {
        yyjson_mut_arr_foreach(node, i, n, v) if (!normalize(d,v,depth+1,strict)) return false;
        return true;
    }
    if (!yyjson_mut_is_obj(node)) return true;
    val *type = yyjson_mut_obj_get(node,"type");
    bool array = yyjson_mut_equals_str(type,"array");
    bool object = yyjson_mut_equals_str(type,"object") || yyjson_mut_obj_get(node,"properties");
    yyjson_mut_arr_foreach(type,i,n,v) {
        if (yyjson_mut_equals_str(v,"array")) array=true;
        if (yyjson_mut_equals_str(v,"object")) object=true;
    }
    if (strict && object && !yyjson_mut_obj_get(node,"additionalProperties") &&
        !yyjson_mut_obj_add_bool(d,node,"additionalProperties",false)) return false;
    val *items = yyjson_mut_obj_get(node,"items");
    if (array && (!items || yyjson_mut_is_null(items))) {
        yyjson_mut_obj_remove_key(node,"items");
        if (!yyjson_mut_obj_add_obj(d,node,"items")) return false;
    }
    static const char *const maps[] = {"properties","patternProperties","definitions","$defs",NULL};
    static const char *const nodes[] = {"items","additionalProperties","contains","not","if","then","else",
                                        "propertyNames","allOf","anyOf","oneOf","prefixItems",NULL};
    yyjson_mut_obj_foreach(node,i,n,k,v) {
        const char *key = yyjson_mut_get_str(k);
        if (in(key,maps)) {
            size_t j,m;
            val *key2,*child;
            yyjson_mut_obj_foreach(v,j,m,key2,child) if (!normalize(d,child,depth+1,strict)) return false;
        } else if (in(key,nodes) && !normalize(d,v,depth+1,strict)) return false;
    }
    return true;
}

static val *parse_object(doc *d, const char *json) {
    yyjson_doc *src = yyjson_read(json,strlen(json),0);
    yyjson_val *root = yyjson_doc_get_root(src);
    val *copy = yyjson_is_obj(root) ? yyjson_val_mut_copy(d,root) : NULL;
    yyjson_doc_free(src);
    return copy;
}

val *cc_tools(call *c, doc *d, bool flat) {
    val *arr = yyjson_mut_arr(d);
    ADD(arr);
    for (size_t i=0; i<c->req->tool_count; ++i) {
        const chacha_tool *t = c->req->tools+i;
        if (!t->name || !*t->name) REJECT("missing function name");
        val *obj = yyjson_mut_arr_add_obj(d,arr);
        ADD(obj);
        if (!flat) {
            ADD(yyjson_mut_obj_add_str(d,obj,"type","function"));
            if (!c->responses) obj = yyjson_mut_obj_add_obj(d,obj,"function");
            ADD(obj);
        }
        ADD(yyjson_mut_obj_add_str(d,obj,"name",t->name));
        if (t->description) ADD(yyjson_mut_obj_add_str(d,obj,"description",t->description));
        if (!flat && (c->responses || t->strict))
            ADD(yyjson_mut_obj_add_bool(d,obj,"strict",t->strict && *t->strict));
        if (!flat && c->responses && !t->parameters_json) {
            val *params=yyjson_mut_obj_add_obj(d,obj,"parameters");
            ADD(params && yyjson_mut_obj_add_str(d,params,"type","object"));
        }
        if (t->parameters_json) {
            val *schema = parse_object(d,t->parameters_json);
            if (!schema || !normalize(d,schema,0,c->responses && t->strict && *t->strict)) REJECT("invalid or too deep tool schema");
            ADD(yyjson_mut_obj_add_val(d,obj,"parameters",schema));
        }
    }
    return arr;
memory:
    cc_fail(c,CHACHA_MEMORY,"tool allocation failed");
out:
    return NULL;
}

bool cc_image(doc *d,val *parts,const chacha_message *m,bool responses) {
    val *item=yyjson_mut_arr_add_obj(d,parts);
    if (!item || !yyjson_mut_obj_add_str(d,item,"type",responses ? "input_image":"image_url")) return false;
    if (responses && !yyjson_mut_obj_add_str(d,item,"detail","auto")) return false;
    val *target=responses ? item:yyjson_mut_obj_add_obj(d,item,"image_url");
    const char *key=responses ? "image_url":"url";
    if (!target) return false;
    if (m->image_url) return yyjson_mut_obj_add_str(d,target,key,m->image_url);
    const char *mime=m->image_mime_type ? m->image_mime_type:"image/png";
    size_t n=strlen(mime)+strlen(m->image_base64)+16;
    char *data=malloc(n);
    if (!data) return false;
    snprintf(data,n,"data:%s;base64,%s",mime,m->image_base64);
    bool ok=yyjson_mut_obj_add_strcpy(d,target,key,data);
    free(data);
    return ok;
}

static bool message(call *c, doc *d, val *msgs, const chacha_message *m, bool cache, bool gemini) {
    bool assistant = m->role && EQ(m->role,"assistant");
    bool tool = m->role && EQ(m->role,"tool");
    if (!m->role || (!assistant && !tool && !EQ(m->role,"user") && !EQ(m->role,"system")))
        REJECT("invalid message role");
    bool image=m->image_url || m->image_base64;
    if (!m->content && !assistant && !image) REJECT("missing text content");
    if (!assistant && (m->reasoning_content || m->encrypted_content || m->tool_call_count))
        REJECT("replay fields require assistant role");
    val *obj = yyjson_mut_arr_add_obj(d,msgs);
    ADD(obj && yyjson_mut_obj_add_str(d,obj,"role",m->role));
    if (tool) {
        if (!m->tool_call_id || !*m->tool_call_id) REJECT("missing tool_call_id");
        ADD(yyjson_mut_obj_add_str(d,obj,"tool_call_id",m->tool_call_id));
    }
    if (image) {
        if (m->cache_breakpoint) REJECT("cache boundary requires separate text message");
        val *parts=yyjson_mut_obj_add_arr(d,obj,"content");
        ADD(parts);
        if (m->content && *m->content) {
            val *part=yyjson_mut_arr_add_obj(d,parts);
            ADD(part && yyjson_mut_obj_add_str(d,part,"type","text") && yyjson_mut_obj_add_str(d,part,"text",m->content));
        }
        ADD(cc_image(d,parts,m,false));
    } else if (m->cache_breakpoint) {
        if (!cache || !m->content || tool) REJECT("unsupported cache breakpoint");
        val *parts = yyjson_mut_obj_add_arr(d,obj,"content");
        val *part = yyjson_mut_arr_add_obj(d,parts);
        ADD(part && yyjson_mut_obj_add_str(d,part,"type","text"));
        ADD(yyjson_mut_obj_add_str(d,part,"text",m->content));
        val *bp = yyjson_mut_obj_add_obj(d,part,"prompt_cache_breakpoint");
        ADD(bp && yyjson_mut_obj_add_str(d,bp,"mode","explicit"));
    } else if (!assistant || (m->content && *m->content)) ADD(yyjson_mut_obj_add_str(d,obj,"content",m->content));
    if (m->reasoning_content) ADD(yyjson_mut_obj_add_str(d,obj,"reasoning_content",m->reasoning_content));
    if (m->encrypted_content) ADD(yyjson_mut_obj_add_str(d,obj,"encrypted_content",m->encrypted_content));
    if (m->tool_call_count) {
        if (!m->tool_calls) REJECT("missing tool calls");
        val *calls = yyjson_mut_obj_add_arr(d,obj,"tool_calls");
        ADD(calls);
        for (size_t i=0; i<m->tool_call_count; ++i) {
            const chacha_tool_call *t = m->tool_calls+i;
            if (!t->id || !*t->id || !t->name || !*t->name) REJECT("missing tool call id or name");
            val *entry = yyjson_mut_arr_add_obj(d,calls);
            ADD(entry && yyjson_mut_obj_add_str(d,entry,"id",t->id));
            ADD(yyjson_mut_obj_add_str(d,entry,"type","function"));
            val *fn = yyjson_mut_obj_add_obj(d,entry,"function");
            ADD(fn && yyjson_mut_obj_add_str(d,fn,"name",t->name));
            ADD(yyjson_mut_obj_add_str(d,fn,"arguments",t->arguments ? t->arguments : ""));
            if (gemini) {
                val *extra = yyjson_mut_obj_add_obj(d,entry,"extra_content");
                val *google = yyjson_mut_obj_add_obj(d,extra,"google");
                const char *sig = t->thought_signature;
                ADD(google && yyjson_mut_obj_add_str(d,google,"thought_signature",
                    sig && *sig ? sig : "skip_thought_signature_validator"));
            }
        }
    }
    return true;
memory:
    cc_fail(c,CHACHA_MEMORY,"message allocation failed");
out:
    return false;
}

static const char *const ark_seed[] = {
    "doubao-seed-evolving",
    "doubao-seed-2-2-turbo-261215",
    "doubao-seed-2-1-pro-260915",
    "doubao-seed-2-1-lite-260915",
    "doubao-seed-2-1-turbo-260628",
    "doubao-seed-2-1-pro-260628",
    "doubao-seed-2-0-pro-260215",
    "doubao-seed-2-0-lite-260428",
    "doubao-seed-2-0-mini-260428",
    "doubao-seed-character-260628",
    "dola-seed-2-1-turbo-260628",
    "seed-2-0-pro-260328",
    "seed-2-0-lite-260428",
    "seed-2-0-mini-260428",
    "seed-2-0-code-preview-260328",
    NULL
};

static const char *field(val *obj, const char *key) {
    const char *s=yyjson_mut_get_str(yyjson_mut_obj_get(obj,key));
    return s ? s : "";
}

// Only these raw keys may enter the wire object. Apply model rules afterwards.
static bool apply_raw(call *c, doc *d, val *root) {
    const chacha_options *o=&c->req->options;
    val *raw=NULL;
    if (EQ(c->provider,"azure") && o->azure_raw_json) {
        raw=parse_object(d,o->azure_raw_json);
        if (!raw) REJECT("azure_raw_json must be an object");
        if (!yyjson_mut_obj_size(raw)) raw=NULL;
    }
    if (!raw && o->raw_json) raw=parse_object(d,o->raw_json);
    if (o->raw_json && !raw) REJECT("raw_json must be an object");
    static const char *const allowed[]={"n","seed","logprobs","top_logprobs","parallel_tool_calls",
        "store","prompt_cache_key","prompt_cache_retention","prompt_cache_options","safety_identifier",
        "reasoning_effort","verbosity","service_tier","modalities","logit_bias","metadata","response_format",NULL};
    size_t i,n;
    val *k,*original;
    yyjson_mut_obj_foreach(raw,i,n,k,original) {
        val *v=original;
        const char *key=yyjson_mut_get_str(k);
        static const char *const response_keys[]={"access_programs","background","conversation","include",
            "input","instructions","max_tool_calls","metadata","parallel_tool_calls","previous_response_id",
            "prompt","prompt_cache_key","prompt_cache_options","prompt_cache_retention","reasoning",
            "response_format","safety_identifier","service_tier","store","stream_options","text","tool_choice",
            "tools","top_logprobs","truncation","user","verbosity",NULL};
        if (c->responses) {
            static const char *const ignored[]={"temperature","max_tokens","max_output_tokens","access_programs",
                "prompt_cache_options","prompt_cache_retention","reasoning_budget_tokens",NULL};
            if (EQ(c->provider,"openai_codex") && in(key,ignored)) continue;
            if (!in(key,response_keys)) REJECT("unsupported Responses option");
            if (EQ(key,"access_programs")) {
                if (!yyjson_mut_is_obj(v)) REJECT("access_programs must be an object");
                size_t j,count;
                val *program,*entry;
                yyjson_mut_obj_foreach(v,j,count,program,entry) {
                    if (yyjson_mut_is_null(entry)) REJECT("null access program");
                    if (yyjson_mut_equals_str(program,"cyber") && !*field(v,"cyber")) REJECT("invalid cyber program");
                }
            }
        } else if (!in(key,allowed)) continue;
        if (strlen(key)!=yyjson_mut_get_len(k) || yyjson_mut_obj_get(root,key)) REJECT("invalid raw option key");
        if (yyjson_mut_is_str(v) && !EQ(key,"input")) {
            char *s=(char *)yyjson_mut_get_str(v);
            if (strlen(s)!=yyjson_mut_get_len(v)) REJECT("invalid raw string");
            s=trim(s,false);
            if (!*s) continue;
            v=yyjson_mut_str(d,s);
            ADD(v);
        }
        if (!c->responses && (EQ(key,"n") || EQ(key,"top_logprobs")) && yyjson_mut_get_sint(v)<=0) continue;
        if (EQ(key,"response_format")) {
            const char *type=yyjson_mut_is_str(v) ? yyjson_mut_get_str(v) : field(v,"type");
            char *type_copy=(char *)yyjson_mut_get_str(yyjson_mut_strcpy(d,type));
            ADD(type_copy);
            type=trim(type_copy,true);
            val *fmt=yyjson_mut_obj_add_obj(d,root,key);
            ADD(fmt);
            if (EQ(type,"json_schema")) {
                val *schema=yyjson_mut_obj_get(v,"json_schema");
                if (!schema) schema=v;
                if (!*field(schema,"name")) REJECT("response schema requires name");
                val *nested=c->responses ? fmt : yyjson_mut_obj_add_obj(d,fmt,"json_schema");
                ADD(nested);
                const char *fields[]={"name","description","strict","schema"};
                for (size_t j=0;j<4;j++) {
                    val *part=yyjson_mut_obj_get(schema,fields[j]);
                    if (part) ADD(yyjson_mut_obj_add_val(d,nested,fields[j],yyjson_mut_val_mut_copy(d,part)));
                }
            } else if (!EQ(type,"text") && !EQ(type,"json_object")) REJECT("unknown response format");
            ADD(yyjson_mut_obj_add_str(d,fmt,"type",type));
            continue;
        }
        if (EQ(key,"metadata") || EQ(key,"logit_bias")) {
            if (!yyjson_mut_is_obj(v)) continue;
            val *map=yyjson_mut_obj(d);
            ADD(map);
            size_t j,count;
            val *name,*value;
            yyjson_mut_obj_foreach(v,j,count,name,value) {
                val *entry=NULL;
                if (EQ(key,"logit_bias")) {
                    if (!yyjson_mut_is_int(value)) continue;
                    entry=yyjson_mut_val_mut_copy(d,value);
                } else if (yyjson_mut_is_str(value)) entry=yyjson_mut_val_mut_copy(d,value);
                else if (yyjson_mut_is_null(value)) entry=yyjson_mut_str(d,"<nil>");
                else {
                    if (yyjson_mut_is_ctn(value)) REJECT("metadata values must be scalar");
                    char *text=yyjson_mut_val_write(value,0,NULL);
                    ADD(text);
                    entry=yyjson_mut_strcpy(d,text);
                    free(text);
                }
                ADD(entry && yyjson_mut_obj_add_val(d,map,yyjson_mut_get_str(name),entry));
            }
            if (yyjson_mut_obj_size(map)) ADD(yyjson_mut_obj_add_val(d,root,key,map));
            continue;
        }
        ADD(yyjson_mut_obj_add_val(d,root,key,yyjson_mut_val_mut_copy(d,v)));
    }
    return true;
memory:
    cc_fail(c,CHACHA_MEMORY,"option allocation failed");
out:
    return false;
}

static bool breakpoints(val *v, bool allowed, bool strip, unsigned depth) {
    if (depth > 64) return false;
    size_t i,n;
    val *key,*item;
    yyjson_mut_arr_foreach(v,i,n,item)
        if (!breakpoints(item,allowed,strip,depth+1)) return false;
    if (strip) yyjson_mut_obj_remove_key(v,"prompt_cache_breakpoint");
    yyjson_mut_obj_foreach(v,i,n,key,item) {
        if (yyjson_mut_equals_str(key,"prompt_cache_breakpoint") &&
            (!allowed || !EQ(field(item,"mode"),"explicit"))) return false;
        if (!breakpoints(item,allowed,strip,depth+1)) return false;
    }
    return true;
}

static bool response_input(call *c, doc *d, val *root, bool cache, bool mini) {
    const chacha_request *q=c->req;
    const chacha_options *o=&q->options;
    if (o->stop_count || o->presence_penalty || o->frequency_penalty)
        REJECT("Responses does not support stop or penalties");
    bool codex=EQ(c->provider,"openai_codex");
    bool subscription=codex && c->client->subscription;
    if (subscription) {
        const char *original=field(root,"instructions");
        buffer instructions={0};
        int failed=cc_append(c,&instructions,original,strlen(original),16*1024*1024);
        for (size_t j=0;j<q->message_count && !failed;j++) {
            const chacha_message *msg=q->messages+j;
            if (!msg->role || !EQ(msg->role,"system") || !msg->content || !*msg->content) continue;
            if (instructions.len) failed=cc_append(c,&instructions,"\n\n",2,16*1024*1024);
            if (!failed) failed=cc_append(c,&instructions,msg->content,strlen(msg->content),16*1024*1024);
        }
        yyjson_mut_obj_remove_key(root,"instructions");
        yyjson_mut_obj_remove_key(root,"store");
        bool ok=!failed && yyjson_mut_obj_add_strcpy(d,root,"instructions",
            instructions.len ? instructions.data:"You are a helpful assistant.");
        free(instructions.data);
        ADD(ok && yyjson_mut_obj_add_false(d,root,"store"));
    }
    val *input=yyjson_mut_obj_get(root,"input");
    if (input) {
        if (q->message_count) REJECT("input conflicts with messages");
        if ((!yyjson_mut_is_arr(input) && !yyjson_mut_is_str(input)) || !breakpoints(input,cache,codex,0))
            REJECT("invalid input or cache breakpoint");
    } else {
        input=yyjson_mut_obj_add_arr(d,root,"input");
        ADD(input);
        size_t generated=0;
        for (size_t i=0;i<q->message_count;i++) {
            const chacha_message *m=q->messages+i;
            if (subscription && m->role && EQ(m->role,"system")) continue;
            bool marked=!codex && m->cache_breakpoint;
            const char *role=m->role ? m->role : "";
            const char *text=m->content ? m->content : "";
            bool assistant=EQ(role,"assistant"), user=EQ(role,"user");
            if (!assistant && m->tool_call_count) REJECT("tool calls require assistant role");
            if (marked && (!cache || EQ(role,"tool"))) REJECT("unsupported cache breakpoint");
            if (EQ(role,"tool")) {
                if (!m->tool_call_id || !*m->tool_call_id) REJECT("missing tool_call_id");
                val *item=yyjson_mut_arr_add_obj(d,input);
                ADD(item && yyjson_mut_obj_add_str(d,item,"type","function_call_output"));
                ADD(yyjson_mut_obj_add_str(d,item,"call_id",m->tool_call_id));
                ADD(yyjson_mut_obj_add_str(d,item,"output",text));
                continue;
            }
            if (!user && !assistant && !EQ(role,"system")) REJECT("invalid message role");
            bool image=m->image_url || m->image_base64;
            if (m->image_base64 && (!m->image_mime_type || !*m->image_mime_type)) REJECT("image MIME type required");
            if (image || text[strspn(text," \t\r\n")] || marked) {
                val *item=yyjson_mut_arr_add_obj(d,input);
                ADD(item && yyjson_mut_obj_add_str(d,item,"role",role));
                if (user || marked) {
                    val *parts=yyjson_mut_obj_add_arr(d,item,"content");
                    if (image && !*text) {
                        ADD(cc_image(d,parts,m,true));
                        continue;
                    }
                    val *part=yyjson_mut_arr_add_obj(d,parts);
                    ADD(part && yyjson_mut_obj_add_str(d,part,"type",assistant ? "output_text":"input_text"));
                    ADD(yyjson_mut_obj_add_str(d,part,"text",text));
                    if (assistant) ADD(yyjson_mut_obj_add_arr(d,part,"annotations"));
                    if (marked) {
                        val *bp=yyjson_mut_obj_add_obj(d,part,"prompt_cache_breakpoint");
                        ADD(bp && yyjson_mut_obj_add_str(d,bp,"mode","explicit"));
                    }
                    if (image) ADD(cc_image(d,parts,m,true));
                } else ADD(yyjson_mut_obj_add_str(d,item,"content",text));
            }
            if (m->tool_call_count && !m->tool_calls) REJECT("missing tool calls");
            for (size_t j=0;j<m->tool_call_count;j++) {
                const chacha_tool_call *t=m->tool_calls+j;
                if (!t->name || !*t->name) REJECT("missing function name");
                val *item=yyjson_mut_arr_add_obj(d,input);
                ADD(item && yyjson_mut_obj_add_str(d,item,"type","function_call"));
                ADD(yyjson_mut_obj_add_str(d,item,"name",t->name));
                ADD(yyjson_mut_obj_add_str(d,item,"arguments",t->arguments && *t->arguments ? t->arguments:"{}"));
                char id[48];
                if (!t->id || !*t->id) snprintf(id,sizeof(id),"call_%zu",++generated);
                ADD(yyjson_mut_obj_add_strcpy(d,item,"call_id",t->id && *t->id ? t->id:id));
            }
        }
        if (!c->count && !yyjson_mut_arr_size(input)) REJECT("messages or raw input required");
    }
    val *tools=yyjson_mut_obj_get(root,"tools");
    if (tools && !yyjson_mut_is_arr(tools)) REJECT("expected tools array");
    if (q->tool_count) {
        val *functions=cc_tools(c,d,false);
        if (!functions) goto out;
        if (!tools) ADD(yyjson_mut_obj_add_val(d,root,"tools",functions));
        else while (yyjson_mut_arr_size(functions))
            ADD(yyjson_mut_arr_append(tools,yyjson_mut_arr_remove_first(functions)));
    }
    val *reason=yyjson_mut_obj_get(root,"reasoning");
    if (reason && (o->reasoning_effort || o->reasoning_details || !yyjson_mut_is_obj(reason)))
        REJECT("invalid reasoning or conflicting public reasoning options");
    if (!reason && (o->reasoning_effort || (o->reasoning_details && !mini))) {
        reason=yyjson_mut_obj_add_obj(d,root,"reasoning");
        ADD(reason);
        if (o->reasoning_effort) ADD(yyjson_mut_obj_add_str(d,reason,"effort",o->reasoning_effort));
        if (o->reasoning_details && !mini) ADD(yyjson_mut_obj_add_str(d,reason,"summary","auto"));
    }
    val *fmt=yyjson_mut_obj_remove_key(root,"response_format");
    val *verbosity=yyjson_mut_obj_remove_key(root,"verbosity");
    if (fmt || verbosity) {
        if (yyjson_mut_obj_get(root,"text")) REJECT("text conflicts with format or verbosity");
        val *text=yyjson_mut_obj_add_obj(d,root,"text");
        ADD(text);
        if (fmt) ADD(yyjson_mut_obj_add_val(d,text,"format",fmt));
        if (verbosity) ADD(yyjson_mut_obj_add_val(d,text,"verbosity",verbosity));
    }
    if (codex && EQ(field(yyjson_mut_obj_get(yyjson_mut_obj_get(root,"text"),"format"),"type"),"json_object")) {
        bool mentioned=yyjson_mut_is_str(input) && strstr(yyjson_mut_get_str(input),"JSON");
        size_t i,n,j,k;
        val *item,*part;
        yyjson_mut_arr_foreach(input,i,n,item) {
            if (strstr(field(item,"content"),"JSON")) mentioned=true;
            val *content=yyjson_mut_obj_get(item,"content");
            yyjson_mut_arr_foreach(content,j,k,part) if (strstr(field(part,"text"),"JSON")) mentioned=true;
        }
        if (!mentioned) {
            if (yyjson_mut_is_str(input)) {
                val *s=yyjson_mut_obj_remove_key(root,"input");
                input=yyjson_mut_obj_add_arr(d,root,"input");
                val *msg=yyjson_mut_arr_add_obj(d,input);
                ADD(msg && yyjson_mut_obj_add_str(d,msg,"type","message") && yyjson_mut_obj_add_str(d,msg,"role","user"));
                ADD(yyjson_mut_obj_add_val(d,msg,"content",s));
            }
            val *msg=yyjson_mut_obj(d);
            ADD(msg && yyjson_mut_obj_add_str(d,msg,"type","message") && yyjson_mut_obj_add_str(d,msg,"role","user"));
            val *content=yyjson_mut_obj_add_arr(d,msg,"content");
            val *p=yyjson_mut_arr_add_obj(d,content);
            ADD(p && yyjson_mut_obj_add_str(d,p,"type","input_text"));
            ADD(yyjson_mut_obj_add_str(d,p,"text","Return the response as JSON.") && yyjson_mut_arr_prepend(input,msg));
        }
    }
    if (yyjson_mut_obj_get(root,"conversation") && yyjson_mut_obj_get(root,"previous_response_id"))
        REJECT("conversation conflicts with previous_response_id");
    if (q->tool_choice && yyjson_mut_obj_get(root,"tool_choice")) REJECT("duplicate tool_choice");
    if (o->user && yyjson_mut_obj_get(root,"user")) REJECT("duplicate user");
    if (c->count && yyjson_mut_obj_get(root,"prompt")) {
        cc_fail(c,CHACHA_UNSUPPORTED,"stored prompts cannot be counted");
        goto out;
    }
    return true;
memory:
    cc_fail(c,CHACHA_MEMORY,"Responses input allocation failed");
out:
    return false;
}

char *cc_payload(call *c, size_t *len) {
    const chacha_request *q=c->req;
    const chacha_options *o=&q->options;
    doc *d=yyjson_mut_doc_new(NULL);
    char *data=NULL, *name=strdup(q->model);
    ADD(d && name);
    char *m=trim(name,true);
    if (strrchr(m,'/')) m=strrchr(m,'/')+1;
    for (size_t i=1; *m && m[i]; ++i)
        if (m[i]=='.' && isdigit((unsigned char)m[i-1]) && isdigit((unsigned char)m[i+1])) m[i]='-';
#define F(id) family(m,id)
    bool azure=EQ(c->provider,"azure"), codex=EQ(c->provider,"openai_codex");
    bool gemini_history=!strncmp(m,"gemini-",7);
    if (azure) m="";
    bool kimi=F("kimi-k3"), fixed=kimi || F("kimi-k2-5") || F("kimi-k2-6");
    bool helium=F("gemini-helium"), neon=F("gemini-4-neon") || F("gemini-4-hydrogen");
    bool gem=helium || neon || F("gemini-4-carbon") || F("gemini-4-argon");
    bool muse_max=F("muse-wonder-1-0") || F("muse-ember-1-0") || F("muse-ember-1-1");
    bool muse=muse_max || F("muse-spark-1-3") || F("muse-spark-1-2") || F("muse-spark-1-1");
    bool adaptive=EQ(m,"minimax-m4") || EQ(m,"minimax-m4-highspeed") || EQ(m,"minimax-m3-1-flash");
    bool mini=adaptive || EQ(m,"minimax-m3");
    bool ark=EQ(c->provider,"ark"), seed=ark && in(m,ark_seed);
    bool deep=F("deepseek-flash") || F("deepseek-v4-1-flash") || F("deepseek-v4-flash") || F("deepseek-v4-pro");
    bool cyber=F("gpt-6-2-cyber") || F("gpt-6-cyber") || F("gpt-5-6-cyber");
    bool astra=F("gpt-6-astra"), terra=F("gpt-6-1-terra");
    bool six=astra || terra || F("gpt-6-sol") || F("gpt-6-luna");
    bool v62=F("gpt-6-2-astra") || F("gpt-6-2-sol"), v63=F("gpt-6-3-astra");
    bool modern=six || (F("gpt-5-6") && !cyber);
    bool cache=modern || v62 || v63 || cyber || F("gpt-6-1-sol");
    bool official=!azure && !c->responses && !strcasecmp(c->client->host,"api.openai.com");
    if (official && (cyber || (q->tool_count && (astra || terra || v62 || v63))))
        REJECT("model requires Responses API");
    if (!azure && !codex && o->reasoning_budget) REJECT("use reasoning effort instead of budget");
    val *root=yyjson_mut_obj(d);
    ADD(root);
    yyjson_mut_doc_set_root(d,root);
    ADD(yyjson_mut_obj_add_str(d,root,"model",q->model));
    if (!apply_raw(c,d,root)) goto out;
    if (c->responses) {
        if (!response_input(c,d,root,cache,mini)) goto out;
        if (q->on_stream || (codex && c->client->subscription)) ADD(yyjson_mut_obj_add_bool(d,root,"stream",true));
        if ((mini || muse) && yyjson_mut_obj_get(root,"tool_choice") && !EQ(field(root,"tool_choice"),"auto"))
            REJECT("only auto tool choice supported");
    } else {
        val *msgs=yyjson_mut_obj_add_arr(d,root,"messages");
        ADD(msgs);
        for (size_t i=0;i<q->message_count;++i)
            if (!message(c,d,msgs,q->messages+i,cache,gemini_history)) goto out;
        if (q->on_stream) {
            val *opts=yyjson_mut_obj_add_obj(d,root,"stream_options");
            ADD(opts && yyjson_mut_obj_add_bool(d,opts,"include_usage",true));
            ADD(yyjson_mut_obj_add_bool(d,root,"stream",true));
        }
        if (q->tool_count) {
            val *tools=cc_tools(c,d,false);
            if (!tools) goto out;
            ADD(yyjson_mut_obj_add_val(d,root,"tools",tools));
        }
    }
    if (q->tool_choice) {
        const char *choice=q->tool_choice;
        if ((mini || muse) && !EQ(choice,"auto")) REJECT("only auto tool choice supported");
        if (EQ(choice,"auto") || EQ(choice,"none") || EQ(choice,"required"))
            ADD(yyjson_mut_obj_add_str(d,root,"tool_choice",choice));
        else {
            val *tc=yyjson_mut_obj_add_obj(d,root,"tool_choice");
            ADD(tc && yyjson_mut_obj_add_str(d,tc,"type","function"));
            val *fn=c->responses ? tc : yyjson_mut_obj_add_obj(d,tc,"function");
            ADD(fn && yyjson_mut_obj_add_str(d,fn,"name",choice));
        }
    }
    if (!codex && o->max_tokens) {
        bool completion=!strncmp(m,"gpt",3) || !strncmp(m,"o1",2) || !strncmp(m,"o3",2) ||
            !strncmp(m,"o4",2) || kimi || muse || mini || (ark && o->max_tokens_include_reasoning);
        ADD(yyjson_mut_obj_add_int(d,root,c->responses ? "max_output_tokens" : completion?"max_completion_tokens":"max_tokens",*o->max_tokens));
    }
    if (o->user) ADD(yyjson_mut_obj_add_str(d,root,"user",o->user));
    val *reason=yyjson_mut_obj_get(root,"reasoning");
    const char *eff=c->responses ? field(reason,"effort") : field(root,"reasoning_effort");
    const char *mode=field(reason,"mode"), *context=field(reason,"context");
    if (*mode && (modern || v62 || v63) && !EQ(mode,"standard") && (v63 || !EQ(mode,"pro")))
        REJECT("unsupported reasoning mode");
    if (*context && modern && !EQ(context,"auto") && !EQ(context,"current_turn") && !EQ(context,"all_turns"))
        REJECT("unsupported reasoning context");
    if (!*eff && !azure) eff=o->reasoning_effort ? o->reasoning_effort : "";
    char *copy=(char *)yyjson_mut_get_str(yyjson_mut_strcpy(d,eff));
    ADD(copy);
    eff=trim(copy,kimi && !c->responses);
    if (!c->responses && kimi && EQ(eff,"xhigh")) eff="max";
    bool none=EQ(eff,"none"), low=EQ(eff,"low"), high=EQ(eff,"high"), max=EQ(eff,"max");
    bool standard=low || high || EQ(eff,"medium"), extended=standard || EQ(eff,"xhigh") || max;
    if (*eff && ((!c->responses && kimi && !low && !high && !max) || (adaptive && !extended) ||
        (mini && !adaptive && !none) || (v62 && none) ||
        ((modern || v63) && !extended && !(none && !astra && !v63)) ||
        (gem && !standard && !(EQ(eff,"minimal") && helium) && !(EQ(eff,"xhigh") && (neon || helium))) ||
        (muse && !(standard || EQ(eff,"minimal") || EQ(eff,"xhigh") || (max && (muse_max || EQ(m,"muse-spark-1-3")))))))
        REJECT("unsupported reasoning effort");
    if (official && q->tool_count && six && !none) REJECT("reasoning with tools requires Responses API");
    yyjson_mut_obj_remove_key(root,"reasoning_effort");
    if (!c->responses && none && (seed || deep)) {
        val *thinking=yyjson_mut_obj_add_obj(d,root,"thinking");
        ADD(thinking && yyjson_mut_obj_add_str(d,thinking,"type","disabled"));
    } else if (!c->responses && *eff) ADD(yyjson_mut_obj_add_str(d,root,"reasoning_effort",eff));
    if (!c->responses && muse && (o->stop_count || yyjson_mut_get_uint(yyjson_mut_obj_get(root,"n"))>1 ||
        *field(root,"verbosity") || yyjson_mut_obj_get(root,"modalities"))) REJECT("unsupported Muse option");
    if (o->stop_count) {
        if (seed && !none && !EQ(eff,"minimal")) REJECT("stop requires thinking disabled");
        val *stop=yyjson_mut_obj_add_arr(d,root,"stop");
        ADD(stop);
        for (size_t j=0;j<o->stop_count;j++) {
            if (!o->stop[j]) REJECT("missing stop string");
            ADD(yyjson_mut_arr_add_str(d,stop,o->stop[j]));
        }
    }
    // A raw effort can disable thinking, so sampling is decided only here.
    bool requested=*eff || *mode || *context || *field(reason,"summary") || *field(reason,"generate_summary");
    bool drop=v62 || v63 || (six && (astra || !none)) || (!strncmp(m,"gpt-5",5) &&
        (!(F("gpt-5-1") || F("gpt-5-2") || F("gpt-5-4")) || (requested && !none)));
    if (!drop && !fixed && !mini && !gem) {
        if (!codex && o->temperature) ADD(yyjson_mut_obj_add_real(d,root,"temperature",*o->temperature));
        if (o->top_p) ADD(yyjson_mut_obj_add_real(d,root,"top_p",*o->top_p));
    }
    if (fixed) yyjson_mut_obj_remove_key(root,"n");
    if (!fixed && !muse && (!seed || EQ(m,"doubao-seed-evolving") || EQ(m,"doubao-seed-character-260628"))) {
        if (o->presence_penalty) ADD(yyjson_mut_obj_add_real(d,root,"presence_penalty",*o->presence_penalty));
        if (o->frequency_penalty) ADD(yyjson_mut_obj_add_real(d,root,"frequency_penalty",*o->frequency_penalty));
    }
    if (c->responses && (fixed || mini || drop)) yyjson_mut_obj_remove_key(root,"top_logprobs");
    if (c->responses && (six || v62 || v63) && drop) {
        val *include=yyjson_mut_obj_get(root,"include");
        for (size_t j=yyjson_mut_arr_size(include); j; --j)
            if (yyjson_mut_equals_str(yyjson_mut_arr_get(include,j-1),"message.output_text.logprobs"))
                yyjson_mut_arr_remove(include,j-1);
        if (include && !yyjson_mut_arr_size(include)) yyjson_mut_obj_remove_key(root,"include");
    }
    if (!c->responses && (muse || seed || drop)) {
        yyjson_mut_obj_remove_key(root,"logprobs");
        yyjson_mut_obj_remove_key(root,"top_logprobs");
        if (muse || seed) yyjson_mut_obj_remove_key(root,"logit_bias");
    }
    const char *key=field(root,"prompt_cache_key");
    size_t chars=0;
    for (const unsigned char *p=(const unsigned char *)key; *p; ++p) if ((*p&192)!=128) ++chars;
    if (chars>64) REJECT("prompt cache key exceeds 64 characters");
    if (codex && *key) {
        for (const unsigned char *p=(const unsigned char *)key;*p;p++)
            if (*p<32 || *p==127) REJECT("invalid cache session header");
        snprintf(c->cache_session,sizeof(c->cache_session),"%s",key);
    }
    val *pc=yyjson_mut_obj_get(root,"prompt_cache_options");
    if (pc) {
        if (ark || F("gpt-5-4") || F("gpt-5-5") || !yyjson_mut_is_obj(pc)) REJECT("invalid prompt_cache_options");
        val *mode=yyjson_mut_obj_get(pc,"mode"), *ttl=yyjson_mut_obj_get(pc,"ttl");
        if ((mode && !yyjson_mut_is_str(mode)) || (ttl && !yyjson_mut_is_str(ttl))) REJECT("invalid cache mode or ttl");
        const char *a=mode?trim((char *)yyjson_mut_get_str(mode),true):"";
        const char *b=ttl?trim((char *)yyjson_mut_get_str(ttl),true):"";
        if (*a && !EQ(a,"implicit") && (kimi || !EQ(a,"explicit"))) REJECT("invalid cache mode");
        if (*b && (kimi ? !EQ(b,"5m") && !EQ(b,"1h") : !EQ(b,"30m"))) REJECT("invalid cache ttl");
        yyjson_mut_obj_remove_key(root,"prompt_cache_options");
        pc=yyjson_mut_obj_add_obj(d,root,"prompt_cache_options");
        ADD(pc);
        if (*a) ADD(yyjson_mut_obj_add_str(d,pc,"mode",a));
        if (*b) ADD(yyjson_mut_obj_add_str(d,pc,"ttl",b));
    }
    if (F("gpt-5-5") && (*key || *field(root,"prompt_cache_retention"))) {
        yyjson_mut_obj_remove_key(root,"prompt_cache_retention");
        ADD(yyjson_mut_obj_add_str(d,root,"prompt_cache_retention","24h"));
    }
    if (cache && yyjson_mut_obj_remove_key(root,"prompt_cache_retention") && !pc) {
        pc=yyjson_mut_obj_add_obj(d,root,"prompt_cache_options");
        ADD(pc && yyjson_mut_obj_add_str(d,pc,"ttl","30m"));
    }
    if (codex) {
        yyjson_mut_obj_remove_key(root,"prompt_cache_options");
        yyjson_mut_obj_remove_key(root,"prompt_cache_retention");
    }
    const char *tier=field(root,"service_tier");
    c->unpriced=ark && *tier && strcasecmp(tier,"auto") && strcasecmp(tier,"default");
    if (c->count) {
        const char *const keep[]={"model","input","instructions","tools","tool_choice","parallel_tool_calls",
            "reasoning","text","conversation","previous_response_id","truncation",NULL};
        yyjson_mut_obj_iter it=yyjson_mut_obj_iter_with(root);
        val *k;
        while ((k=yyjson_mut_obj_iter_next(&it)))
            if (!in(yyjson_mut_get_str(k),keep)) yyjson_mut_obj_iter_remove(&it);
    }
    yyjson_write_err err;
    data=yyjson_mut_write_opts(d,0,NULL,len,&err);
    if (!data && err.code!=YYJSON_WRITE_ERROR_MEMORY_ALLOCATION) REJECT("invalid request string or number");
    if (data) goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"request allocation failed");
out:
    free(name);
    yyjson_mut_doc_free(d);
    return data;
}
