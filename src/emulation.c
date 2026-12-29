#include "internal.h"
#include "yyjson.h"
#include <ctype.h>
#include <strings.h>
#include <time.h>

yyjson_mut_val *cc_tools(call *c, yyjson_mut_doc *doc, bool flat);

static char *mask(const char *s) {
    size_t len=strlen(s);
    if (len > (SIZE_MAX-1)/2) return NULL;
    char *out=malloc(2*len+1);
    if (!out) return NULL;
    char *p=out;
    for (size_t i=0;i<len;) {
        if (!i || (!isalnum((unsigned char)s[i-1]) && s[i-1]!='_')) {
            size_t n=!strncasecmp(s+i,"search",6) ? 6 : !strncasecmp(s+i,"open_url",8) ? 8 : 0;
            if (n) {
                size_t j=i+n+strspn(s+i+n," \t\r\n");
                if (s[j]=='(') {
                    const char *replace=n==6?"sssss_ (":"oooo_ (";
                    memcpy(p,replace,strlen(replace));
                    p+=strlen(replace);
                    i=j+1;
                    continue;
                }
            }
        }
        *p++=s[i++];
    }
    *p=0;
    return out;
}

static chacha_result *decide(call *c, chacha_request q) {
    yyjson_mut_doc *d=yyjson_mut_doc_new(NULL);
    chacha_result *result=NULL;
    chacha_message *messages=calloc(c->req->message_count+1,sizeof(*messages));
    char *spec=NULL, *prompt=NULL;
    if (!d || !messages) goto memory;
    yyjson_mut_val *tools=cc_tools(c,d,true);
    if (!tools) goto cleanup;
    yyjson_mut_doc_set_root(d,tools);
    spec=yyjson_mut_write(d,0,NULL);
    if (!spec) goto memory;
    const char *choice=c->req->tool_choice ? c->req->tool_choice : "auto";
    size_t cap=strlen(spec)+strlen(choice)+512;
    prompt=malloc(cap);
    if (!prompt) goto memory;
    snprintf(prompt,cap,"Decide whether to call tools. Return only JSON between JSON_BEGIN and JSON_END. "
        "Use {\"tools\":[{\"tool\":\"name\",\"arguments\":{}}]} or {\"tools\":[]} if no tool is needed. "
        "Use only the listed names. Tool choice is auto, none, required, or an exact name.\n"
        "Tool choice: %s\nAvailable tools: %s",choice,spec);
    messages[0]=(chacha_message){.role="system",.content=prompt};
    q.messages=messages;
    q.message_count=1;
    for (size_t i=0;i<c->req->message_count;++i) {
        chacha_message msg=c->req->messages[i];
        if (msg.role && !strcmp(msg.role,"system")) {
            if (msg.cache_breakpoint) {
                cc_fail(c,CHACHA_CONFIG,"cannot preserve system cache breakpoint during emulation");
                goto cleanup;
            }
            continue;
        }
        if (msg.content && !(msg.content=mask(msg.content))) goto memory;
        messages[q.message_count++]=msg;
    }
    result=cc_once(c->client,&q,c->err,c->deadline,NULL);
    goto cleanup;
memory:
    cc_fail(c,CHACHA_MEMORY,"decision prompt allocation failed");
cleanup:
    if (messages) for (size_t i=1;i<=c->req->message_count;i++) free((void *)messages[i].content);
    free(messages);
    free(prompt);
    free(spec);
    yyjson_mut_doc_free(d);
    return result;
}

// Prefer marked JSON. A direct object or a fenced JSON block also works.
static int decision(call *c, chacha_result *r) {
    const char *s=strstr(r->text,"JSON_BEGIN");
    s=s ? s+10 : r->text;
    s=strchr(s,'{');
    if (!s) return cc_fail(c,CHACHA_PROTOCOL,"missing tool decision");
    yyjson_doc *doc=yyjson_read(s,strlen(s),YYJSON_READ_STOP_WHEN_DONE);
    yyjson_val *obj=yyjson_doc_get_root(doc);
    yyjson_val *tools=yyjson_obj_get(obj,"tools");
    size_t n=tools ? yyjson_arr_size(tools) : 1;
    int rc=-1;
    if ((!tools && !yyjson_obj_get(obj,"tool")) ||
        (tools && !yyjson_is_arr(tools) && !yyjson_is_null(tools)) || n>256 ||
        r->choice_count!=1 || r->choices[0].tool_call_count) goto invalid;
    chacha_choice *ch=r->choices;
    if (n && !(ch->tool_calls=calloc(n,sizeof(*ch->tool_calls)))) goto memory;
    struct timespec time;
    clock_gettime(CLOCK_REALTIME,&time);
    for (size_t i=0;i<n;i++) {
        yyjson_val *item=tools ? yyjson_arr_get(tools,i) : obj;
        yyjson_val *name=yyjson_obj_get(item,"tool"), *args=yyjson_obj_get(item,"arguments");
        if (!yyjson_is_obj(item)) goto invalid;
        if (!name || yyjson_is_null(name)) continue;
        const char *fn=yyjson_get_str(name);
        if (!fn || strlen(fn)!=yyjson_get_len(name)) goto invalid;
        while (isspace((unsigned char)*fn)) ++fn;
        size_t length=strlen(fn);
        while (length && isspace((unsigned char)fn[length-1])) --length;
        if (!length) continue;
        if (!*fn) continue;
        bool known=false;
        for (size_t j=0;j<c->req->tool_count;j++)
            if (strlen(c->req->tools[j].name)==length && !strncmp(fn,c->req->tools[j].name,length)) known=true;
        if (!known) { r->dropped_unknown_tools=true; continue; }
        size_t idx=ch->tool_call_count++;
        chacha_tool_call *t=ch->tool_calls+idx;
        char id[96];
        snprintf(id,sizeof(id),"emulated_%ld%09ld_%zu",time.tv_sec,time.tv_nsec,idx);
        t->index=idx;
        t->name=strndup(fn,length);
        t->arguments=args ? yyjson_val_write(args,0,NULL) : strdup("{}");
        t->id=strdup(id);
        if (!t->name || !t->arguments || !t->id) goto memory;
    }
    const char *choice=c->req->tool_choice;
    if (choice && strcmp(choice,"auto")) {
        if (!strcmp(choice,"required")) {
            if (!ch->tool_call_count) goto invalid;
        } else if (!strcmp(choice,"none")) {
            if (ch->tool_call_count) goto invalid;
        } else if (ch->tool_call_count!=1 || strcmp(ch->tool_calls[0].name,choice)) goto invalid;
    }
    rc=ch->tool_call_count ? 1 : 0;
    if (rc) {
        r->text[0]=0;
        r->text_len=ch->text_len=0;
        free(r->finish_reason);
        ch->finish_reason=r->finish_reason=NULL;
    }
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"decision allocation failed");
    goto out;
invalid:
    cc_fail(c,CHACHA_PROTOCOL,"invalid tool decision or tool choice mismatch");
out:
    yyjson_doc_free(doc);
    return rc;
}

chacha_result *cc_emulate(const chacha_client *cl, const chacha_request *req, chacha_error *err, long deadline) {
    call c={.client=cl,.req=req,.err=err,.deadline=deadline};
    chacha_request q=*req;
    q.on_stream=NULL;
    q.emulation=CHACHA_OFF;
    chacha_usage prefix={0};
    if (req->emulation==CHACHA_FALLBACK) {
        chacha_result *first=cc_once(cl,&q,err,deadline,NULL);
        if (!first || (first->choice_count && first->choices[0].tool_call_count)) return first;
        prefix=first->usage;
        chacha_result_free(first);
    }
    q.tools=NULL;
    q.tool_count=0;
    q.tool_choice=NULL;
    chacha_result *r=decide(&c,q);
    if (!r) return NULL;
    int rc=decision(&c,r);
    if (rc<0) { chacha_result_free(r); return NULL; }
    cc_merge_usage(&prefix,&r->usage);
    bool dropped=r->dropped_unknown_tools;
    if (rc) r->usage=prefix;
    else {
        chacha_result_free(r);
        q.on_stream=req->on_stream;
        r=cc_once(cl,&q,err,deadline,&prefix);
    }
    if (r) {
        r->emulated=true;
        r->dropped_unknown_tools=dropped;
    }
    return r;
}
