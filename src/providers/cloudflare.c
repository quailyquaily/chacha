#include "openai_internal.h"
#include <strings.h>

#define EQ(a,b) (!strcmp((a),(b)))
#define ADD(x) do { if (!(x)) goto memory; } while (0)
#define INVALID(msg) do { cc_fail(c,CHACHA_CONFIG,msg); goto out; } while (0)
typedef yyjson_mut_val val;

char *cc_cloudflare_payload(call *c,size_t *len) {
    const chacha_request *q=c->req;
    const chacha_options *o=&q->options;
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    char *body=NULL;
    ADD(d);
    val *root=yyjson_mut_obj(d);
    if (o->raw_json) {
        yyjson_doc *raw=yyjson_read(o->raw_json,strlen(o->raw_json),0);
        root=yyjson_val_mut_copy(d,yyjson_doc_get_root(raw));
        yyjson_doc_free(raw);
    }
    if (!yyjson_mut_is_obj(root)) INVALID("expected Cloudflare options object");
    yyjson_mut_doc_set_root(d,root);
    if (yyjson_mut_get_bool(yyjson_mut_obj_get(root,"stream"))) INVALID("Cloudflare streaming unsupported");
    bool flat=false;
    for (const char *p=q->model;*p;p++) if (!strncasecmp(p,"gpt-oss",7)) flat=true;
    if (!yyjson_mut_obj_get(root,"messages") && !yyjson_mut_obj_get(root,"input") && !yyjson_mut_obj_get(root,"prompt")) {
        val *arr=yyjson_mut_obj_add_arr(d,root,flat ? "input":"messages");
        ADD(arr);
        for (size_t i=0;i<q->message_count;i++) {
            const chacha_message *m=q->messages+i;
            const char *s=m->content ? m->content:"", *role=m->role ? m->role:"";
            bool tool=EQ(role,"tool"), image=m->image_url || m->image_base64;
            if ((image && (flat || !EQ(role,"user"))) || !*role ||
                (m->tool_call_count && (!m->tool_calls || !EQ(role,"assistant")))) INVALID("invalid Cloudflare message");
            if (tool && (!m->tool_call_id || !*m->tool_call_id)) INVALID("missing tool_call_id");
            val *msg=NULL;
            if (*s || image || tool || (!flat && m->tool_call_count)) {
                msg=yyjson_mut_arr_add_obj(d,arr);
                ADD(msg);
                if (tool && flat) {
                    ADD(yyjson_mut_obj_add_str(d,msg,"type","function_call_output"));
                    ADD(yyjson_mut_obj_add_str(d,msg,"call_id",m->tool_call_id));
                    ADD(yyjson_mut_obj_add_str(d,msg,"output",s));
                    continue;
                }
                ADD(yyjson_mut_obj_add_str(d,msg,"role",role));
                if (tool) ADD(yyjson_mut_obj_add_str(d,msg,"tool_call_id",m->tool_call_id));
                if (image) {
                    val *parts=yyjson_mut_obj_add_arr(d,msg,"content");
                    if (*s) {
                        val *text=yyjson_mut_arr_add_obj(d,parts);
                        ADD(text && yyjson_mut_obj_add_str(d,text,"type","text") && yyjson_mut_obj_add_str(d,text,"text",s));
                    }
                    ADD(cc_image(d,parts,m,false));
                } else if (*s || tool) ADD(yyjson_mut_obj_add_str(d,msg,"content",s));
            }
            if (!m->tool_call_count) continue;
            val *calls=flat ? arr:yyjson_mut_obj_add_arr(d,msg,"tool_calls");
            for (size_t j=0;j<m->tool_call_count;j++) {
                const chacha_tool_call *t=m->tool_calls+j;
                if (!t->name || !*t->name) INVALID("missing function name");
                char id[48];
                snprintf(id,sizeof(id),"call_%zu",j+1);
                val *obj=yyjson_mut_arr_add_obj(d,calls);
                ADD(obj && yyjson_mut_obj_add_str(d,obj,"type",flat ? "function_call":"function"));
                ADD(yyjson_mut_obj_add_strcpy(d,obj,flat ? "call_id":"id",t->id && *t->id ? t->id:id));
                val *fn=flat ? obj:yyjson_mut_obj_add_obj(d,obj,"function");
                ADD(fn && yyjson_mut_obj_add_str(d,fn,"name",t->name));
                ADD(yyjson_mut_obj_add_str(d,fn,"arguments",t->arguments && *t->arguments ? t->arguments:"{}"));
            }
        }
    }
    if (q->tool_count && !yyjson_mut_obj_get(root,"tools")) {
        val *tools=cc_tools(c,d,false);
        if (!tools) goto out;
        size_t i,n;
        val *item;
        yyjson_mut_arr_foreach(tools,i,n,item) {
            val *fn=yyjson_mut_obj_get(item,"function");
            if (!yyjson_mut_obj_get(fn,"parameters")) {
                val *params=yyjson_mut_obj_add_obj(d,fn,"parameters");
                ADD(params && yyjson_mut_obj_add_str(d,params,"type","object"));
            }
            if (flat) {
                yyjson_mut_obj_remove_key(item,"function");
                val *key,*v;
                size_t j,m;
                yyjson_mut_obj_foreach(fn,j,m,key,v) ADD(yyjson_mut_obj_add_val(d,item,yyjson_mut_get_str(key),yyjson_mut_val_mut_copy(d,v)));
            }
        }
        ADD(yyjson_mut_obj_add_val(d,root,"tools",tools));
    }
    const char *choice=q->tool_choice;
    if (choice && !yyjson_mut_obj_get(root,"tool_choice")) {
        if (EQ(choice,"auto") || EQ(choice,"none") || EQ(choice,"required"))
            ADD(yyjson_mut_obj_add_str(d,root,"tool_choice",choice));
        else {
            val *v=yyjson_mut_obj_add_obj(d,root,"tool_choice");
            ADD(v && yyjson_mut_obj_add_str(d,v,"type","function"));
            val *fn=flat ? v:yyjson_mut_obj_add_obj(d,v,"function");
            ADD(fn && yyjson_mut_obj_add_str(d,fn,"name",choice));
        }
    }
    const double *fields[]={o->temperature,o->top_p,o->frequency_penalty,o->presence_penalty};
    const char *names[]={"temperature","top_p","frequency_penalty","presence_penalty"};
    for (int i=0;i<4;i++) if (fields[i] && !yyjson_mut_obj_get(root,names[i]))
        ADD(yyjson_mut_obj_add_real(d,root,names[i],*fields[i]));
    if (o->max_tokens && !yyjson_mut_obj_get(root,"max_tokens")) ADD(yyjson_mut_obj_add_int(d,root,"max_tokens",*o->max_tokens));
    if (o->stop_count && !yyjson_mut_obj_get(root,"stop")) {
        val *arr=yyjson_mut_obj_add_arr(d,root,"stop");
        for (size_t i=0;i<o->stop_count;i++) ADD(o->stop[i] && yyjson_mut_arr_add_str(d,arr,o->stop[i]));
    }
    body=yyjson_mut_write(d,0,len);
    if (!body) INVALID("invalid Cloudflare payload");
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"Cloudflare request allocation failed");
out:
    yyjson_mut_doc_free(d);
    return body;
}

static int calls(call *c,chacha_choice *ch,yyjson_val *arr) {
    size_t i,n;
    yyjson_val *v;
    yyjson_arr_foreach(arr,i,n,v) {
        const char *type=cc_string(v,"type");
        if (*type && !EQ(type,"function") && !EQ(type,"function_call")) continue;
        yyjson_val *fn=yyjson_obj_get(v,"function");
        if (!fn) fn=v;
        const char *name=cc_string(fn,"name"), *id=cc_string(v,"id");
        if (!*id) id=cc_string(v,"call_id");
        if (!*name) continue;
        chacha_tool_call *t=cc_tool(c,ch,ch->tool_call_count);
        if (!t) return -1;
        yyjson_val *args=yyjson_obj_get(fn,"arguments");
        if (!args) args=yyjson_obj_get(v,"input");
        t->id=strdup(id);
        t->name=strdup(name);
        t->arguments=yyjson_is_str(args) ? strdup(yyjson_get_str(args)):args ? yyjson_val_write(args,0,NULL):strdup("{}");
        ADD(t->id && t->name && t->arguments);
    }
    return 0;
memory:
    return cc_fail(c,CHACHA_MEMORY,"Cloudflare tool allocation failed");
}

int cc_cloudflare(call *c,yyjson_val *obj) {
    yyjson_val *r=yyjson_obj_get(obj,"result");
    if (!yyjson_get_bool(yyjson_obj_get(obj,"success")) || yyjson_arr_size(yyjson_obj_get(obj,"errors")) || !yyjson_is_obj(r))
        return cc_fail(c,CHACHA_PROTOCOL,"Cloudflare returned an error");
    chacha_choice *ch=cc_choice(c->result,0);
    ADD(ch);
    const char *model=cc_string(r,"model"), *reason=cc_string(r,"finish_reason"), *status=cc_string(r,"status");
    c->result->model=strdup(*model ? model:c->req->model);
    ADD(c->result->model);
    if (EQ(status,"completed") && !*reason) reason="stop";
    const char *s=cc_string(r,"response");
    if (!*s) s=cc_string(r,"text");
    if (!*s) s=cc_string(r,"output_text");
    ADD(cc_save(&ch->text,s,false));
    yyjson_val *output=yyjson_obj_get(r,"output"),*item,*part;
    size_t i,n,j,m;
    yyjson_arr_foreach(output,i,n,item) {
        yyjson_val *content=yyjson_obj_get(item,"content");
        yyjson_arr_foreach(content,j,m,part) {
            if (EQ(cc_string(part,"type"),"refusal")) reason="content_filter";
            if (!*s) ADD(cc_save(&ch->text,cc_string(part,"text"),true));
        }
    }
    if (calls(c,ch,yyjson_obj_get(r,"tool_calls"))) return -1;
    if (!ch->tool_call_count && calls(c,ch,output)) return -1;
    yyjson_val *choices=yyjson_obj_get(r,"choices");
    bool take=!ch->text;
    yyjson_arr_foreach(choices,i,n,item) {
        yyjson_val *msg=yyjson_obj_get(item,"message");
        if (take) ADD(cc_save(&ch->text,cc_string(msg,"content"),true));
        const char *stop=cc_string(item,"finish_reason");
        if (*stop && (!*reason || EQ(reason,"stop"))) reason=stop;
        if (*cc_string(msg,"refusal")) reason="content_filter";
        if (!ch->tool_call_count && calls(c,ch,yyjson_obj_get(msg,"tool_calls"))) return -1;
    }
    if (*status && !EQ(status,"completed")) reason=status;
    ADD(cc_save(&ch->finish_reason,reason,false));
    ch->text_len=ch->text ? strlen(ch->text):0;
    yyjson_val *u=yyjson_obj_get(r,"usage");
    if (u) {
        chacha_usage *usage=&c->result->usage;
        usage->present=true;
        usage->prompt_tokens=yyjson_get_uint(yyjson_obj_get(u,"prompt_tokens"));
        if (!usage->prompt_tokens) usage->prompt_tokens=yyjson_get_uint(yyjson_obj_get(u,"input_tokens"));
        usage->completion_tokens=yyjson_get_uint(yyjson_obj_get(u,"completion_tokens"));
        if (!usage->completion_tokens) usage->completion_tokens=yyjson_get_uint(yyjson_obj_get(u,"output_tokens"));
        usage->total_tokens=yyjson_get_uint(yyjson_obj_get(u,"total_tokens"));
        usage->cached_tokens=yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(u,"input_tokens_details"),"cached_tokens"));
        if (!usage->cached_tokens) usage->cached_tokens=yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(u,"prompt_tokens_details"),"cached_tokens"));
    }
    return 0;
memory:
    return cc_fail(c,CHACHA_MEMORY,"Cloudflare result allocation failed");
}
