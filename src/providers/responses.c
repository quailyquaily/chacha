#include "openai_internal.h"

static int text(call *c, chacha_choice *ch, yyjson_val *value) {
    const char *s = yyjson_get_str(value);
    if (!s) return cc_fail(c, CHACHA_PROTOCOL, "missing output text");
    buffer b = {(char *)ch->text, ch->text_len, c->text_cap[0]};
    if (cc_append(c, &b, s, yyjson_get_len(value), 16*1024*1024)) return -1;
    ch->text = b.data;
    ch->text_len = b.len;
    c->text_cap[0] = b.cap;
    return 0;
}

static int function(call *c, chacha_choice *ch, yyjson_val *item, size_t index,
                    bool delta, bool notify) {
    const char *id = cc_string(item, "call_id");
    const char *name = cc_string(item, "name");
    const char *args = cc_string(item, delta ? "delta" : "arguments");
    // A final response may omit intermediate output items and renumber the rest.
    if (*id) {
        for (size_t j=0; j<ch->tool_call_count; ++j) {
            const chacha_tool_call *t = ch->tool_calls+j;
            if (t->id && !strcmp(t->id,id)) { index = t->index; break; }
        }
    }
    chacha_tool_call *t = cc_tool(c,ch,index);
    if (!t) return -1;
    if (!*id && !t->id) {
        id = cc_string(item,"item_id");
        if (!*id) id = cc_string(item,"id");
    }
    if (!cc_save(&t->id,id,false) || !cc_save(&t->name,name,false) ||
        !cc_save(&t->arguments,args,delta))
        return cc_fail(c,CHACHA_MEMORY,"function allocation failed");
    if (notify && c->req->on_stream) {
        chacha_tool_call part = {.index=index,.id=t->id,.name=t->name,.arguments=delta ? args : ""};
        return cc_emit(c,(chacha_event){.tool_delta=&part,.raw=c->raw});
    }
    return 0;
}

static int usage(call *c, yyjson_val *obj) {
    if (!obj || yyjson_is_null(obj)) return 0;
    if (!yyjson_is_obj(obj)) return cc_fail(c,CHACHA_PROTOCOL,"invalid usage");
    yyjson_val *in = yyjson_obj_get(obj,"input_tokens_details");
    yyjson_val *out = yyjson_obj_get(obj,"output_tokens_details");
    yyjson_val *fields[] = {
        yyjson_obj_get(obj,"input_tokens"), yyjson_obj_get(obj,"output_tokens"),
        yyjson_obj_get(obj,"total_tokens"), yyjson_obj_get(in,"cached_tokens"),
        yyjson_obj_get(in,"cache_write_tokens"), yyjson_obj_get(in,"orchestration_input_tokens"),
        yyjson_obj_get(in,"orchestration_input_cached_tokens"), yyjson_obj_get(out,"orchestration_output_tokens")
    };
    uint64_t v[8];
    for (size_t i=0; i<8; i++) {
        if (fields[i] && !yyjson_is_null(fields[i]) &&
            (!yyjson_is_uint(fields[i]) || yyjson_get_uint(fields[i])>INT64_MAX))
            return cc_fail(c,CHACHA_PROTOCOL,"invalid token count");
        v[i] = yyjson_get_uint(fields[i]);
    }
    c->result->usage = (chacha_usage){.present=true,.prompt_tokens=v[0]+v[5],
        .completion_tokens=v[1]+v[7],.total_tokens=v[2],.cached_tokens=v[3]+v[6],.cache_write_tokens=v[4]};
    return 0;
}

static int response_error(call *c, yyjson_val *response, const char *fallback) {
    const char *msg=cc_string(yyjson_obj_get(response,"incomplete_details"),"reason");
    if (!*msg) msg=cc_string(yyjson_obj_get(response,"error"),"message");
    if (!*msg) msg=cc_string(response,"message");
    return cc_fail(c,CHACHA_PROTOCOL,*msg ? msg : fallback);
}

static int decode_response(call *c, chacha_choice *ch, yyjson_val *response) {
    const char *status = cc_string(response,"status");
    if (!strcmp(status,"incomplete") || !strcmp(status,"failed") || yyjson_is_obj(yyjson_obj_get(response,"error")))
        return response_error(c,response,*status ? status : "response failed");
    bool completed=!strcmp(status,"completed");
    if (!yyjson_is_obj(response) || ((c->req->on_stream || c->event_stream) && *status && !completed))
        return cc_fail(c,CHACHA_PROTOCOL,"expected completed response");
    yyjson_val *output = yyjson_obj_get(response,"output");
    if ((!output && !*status) || (output && !yyjson_is_arr(output)))
        return cc_fail(c,CHACHA_PROTOCOL,"invalid response output");
    const char *model=cc_string(response,"model"), *id=cc_string(response,"id");
    if (*model && !(c->result->model=strdup(model))) goto memory;
    if (*id && !(c->result->id=strdup(id))) goto memory;
    if (usage(c,yyjson_obj_get(response,"usage"))) return -1;

    // Completed fields supersede streamed deltas. Empty fields retain the fallback.
    bool got_text=false, got_summary=false, got_thinking=false;
    size_t i,n,j,m;
    yyjson_val *item,*part;
    yyjson_arr_foreach(output,i,n,item) {
        const char *type=cc_string(item,"type");
        yyjson_val *content=yyjson_obj_get(item,"content");
        if (!strcmp(type,"message")) {
            yyjson_arr_foreach(content,j,m,part) {
                const char *kind=cc_string(part,"type");
                if (!strcmp(kind,"output_text") && *cc_string(part,"text")) {
                    if (!got_text) ch->text_len=0;
                    got_text=true;
                    if (text(c,ch,yyjson_obj_get(part,"text"))) return -1;
                } else if (!strcmp(kind,"refusal")) {
                    const char *msg=cc_string(part,"refusal");
                    if (!cc_save(&ch->refusal,*msg ? msg : "refused",false)) goto memory;
                }
            }
        } else if (!strcmp(type,"function_call")) {
            if (function(c,ch,item,i,false,false)) return -1;
        } else if (!strcmp(type,"reasoning")) {
            yyjson_val *summary=yyjson_obj_get(item,"summary");
            yyjson_arr_foreach(summary,j,m,part) {
                const char *s=cc_string(part,"text");
                if (!*s) continue;
                if (!cc_save(&ch->reasoning_summary,s,got_summary)) goto memory;
                got_summary=true;
            }
            yyjson_arr_foreach(content,j,m,part) {
                const char *s=cc_string(part,"text");
                if (!*s) continue;
                if (!cc_save(&ch->reasoning_content,s,got_thinking)) goto memory;
                got_thinking=true;
            }
            if (!cc_save(&ch->encrypted_content,cc_string(item,"encrypted_content"),false)) goto memory;
        }
    }
    if (completed && !cc_save(&ch->finish_reason,ch->tool_call_count ? "tool_calls":"stop",false)) goto memory;
    c->done=true;
    return 0;
memory:
    return cc_fail(c,CHACHA_MEMORY,"response allocation failed");
}

int cc_response(call *c, yyjson_val *obj) {
    if (c->count) {
        yyjson_val *value=yyjson_obj_get(obj,"input_tokens");
        if (!yyjson_is_uint(value) || yyjson_get_uint(value)>INT64_MAX) return cc_fail(c,CHACHA_PROTOCOL,"missing or invalid input_tokens");
        *c->count=yyjson_get_uint(value);
        return 0;
    }
    chacha_choice *ch=cc_choice(c->result,0);
    if (!ch) return cc_fail(c,CHACHA_MEMORY,"choice allocation failed");
    if (!c->req->on_stream && !c->event_stream) return decode_response(c,ch,obj);
    const char *type=cc_string(obj,"type");
    const char *delta=cc_string(obj,"delta");
    yyjson_val *index=yyjson_obj_get(obj,"output_index");
    if (index && !yyjson_is_uint(index)) return cc_fail(c,CHACHA_PROTOCOL,"invalid output index");
    size_t pos=yyjson_get_uint(index);
    chacha_event event={.raw=c->raw};
    if (!strcmp(type,"response.completed")) {
        if (decode_response(c,ch,yyjson_obj_get(obj,"response"))) return -1;
    } else if (!strcmp(type,"response.failed") || !strcmp(type,"response.incomplete") ||
               !strcmp(type,"error") || !strcmp(type,"response.error")) {
        yyjson_val *response=yyjson_obj_get(obj,"response");
        return response_error(c,response ? response : obj,type);
    } else if (!strcmp(type,"response.output_text.delta")) {
        yyjson_val *v=yyjson_obj_get(obj,"delta");
        if (text(c,ch,v)) return -1;
        event.text=delta;
        event.text_len=yyjson_get_len(v);
    } else if (!strcmp(type,"response.reasoning_summary_text.delta") ||
               !strcmp(type,"response.reasoning_text.delta")) {
        if (c->req->options.reasoning_details && *delta) {
            event.reasoning_is_summary=!strcmp(type,"response.reasoning_summary_text.delta");
            event.reasoning_delta=delta;
            const char **dst=event.reasoning_is_summary ? &ch->reasoning_summary : &ch->reasoning_content;
            if (!cc_save(dst,delta,true)) return cc_fail(c,CHACHA_MEMORY,"reasoning allocation failed");
        }
    } else if (!strcmp(type,"response.output_item.added") || !strcmp(type,"response.output_item.done")) {
        yyjson_val *item=yyjson_obj_get(obj,"item");
        if (!strcmp(cc_string(item,"type"),"function_call") && function(c,ch,item,pos,false,false)) return -1;
    } else if (!strcmp(type,"response.function_call_arguments.delta") ||
               !strcmp(type,"response.function_call_arguments.done")) {
        return function(c,ch,obj,pos,!strcmp(type,"response.function_call_arguments.delta"),true);
    }
    return c->req->on_stream ? cc_emit(c,event) : 0;
}
