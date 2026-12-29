#include "internal.h"
#include <assert.h>

#define BODY "HTTP/1.1 200 OK\r\n\r\n"
#define USE ",\"usage\":{\"prompt_tokens\":1,\"total_tokens\":1}"
#define JSON(text) BODY "{\"choices\":[{\"message\":{\"content\":\"" text "\"},\"finish_reason\":\"stop\"}]" USE "}"
static const char *responses[3];
static int sent, events;
static char payload[8192];
static chacha_usage final;

static int exchange(call *c,const char *wire,size_t len) {
    assert(sent<3 && responses[sent] && len<sizeof(payload));
    strcpy(payload,strstr(wire,"\r\n\r\n")+4);
    if (c->req->emulation==CHACHA_OFF && strstr(payload,"Available tools")) {
        assert(!strstr(payload,"\"stream\":true"));
        assert(!strstr(payload,"private-system"));
        assert(strstr(payload,"sssss_ ("));
    }
    const char *p=responses[sent++];
    while (*p) {
        int rc=http_feed(c,p++,1);
        if (rc) return rc;
    }
    return http_eof(c);
}

static int collect(void *ctx,const chacha_event *ev) {
    (void)ctx;
    if (ev->done) final=ev->usage;
    else if (ev->tool_delta) {
        const char *names[]={"get_","time",""};
        assert(events>=2 && events<5);
        assert(!strcmp(ev->tool_delta->name,names[events-2]));
    } else if (ev->reasoning_delta) assert(!strcmp(ev->reasoning_delta,"think"));
    else assert(ev->text_len==1 && ev->text[0]=='A');
    ++events;
    return 0;
}

static chacha_result *run(chacha_client *cl,chacha_request *req) {
    chacha_error err;
    sent=events=0;
    chacha_result *r=chacha_chat(cl,req,&err);
    if (!r) fprintf(stderr,"%s\n",err.message);
    assert(r);
    return r;
}

int main(void) {
    chacha_client *cl=chacha_client_new(NULL,NULL);
    assert(cl);
    cl->exchange=exchange;
    chacha_message messages[]={{.role="system",.content="private-system"},{.role="user",.content="search(abc)"}};
    chacha_tool tool={.name="get_time",.parameters_json="{\"properties\":{\"x\":{\"type\":[\"array\",\"null\"]}}}"};
    chacha_request q={.model="demo",.messages=messages,.message_count=2,.tools=&tool,.tool_count=1,
                      .on_stream=collect,.options={.reasoning_details=true}};
    char raw[4096]=BODY;
    FILE *fp=fopen("tests/fixtures/tools.sse","rb");
    assert(fp);
    size_t n=fread(raw+strlen(BODY),1,4000,fp);
    fclose(fp);
    raw[strlen(BODY)+n]=0;
    responses[0]=raw;
    chacha_result *r=run(cl,&q);
    assert(events==6 && r->choice_count==2 && r->raw_count==5 && !strcmp(r->text,"AB"));
    assert(strstr(payload,"\"items\":{}") && !strstr(tool.parameters_json,"items"));
    assert(!strcmp(r->choices[0].encrypted_content,"new") && !strcmp(r->choices[1].reasoning_content,"other"));
    assert(!strcmp(r->choices[0].tool_calls[0].arguments,"{\"x\":1}"));
    assert(final.cached_tokens==20 && final.cache_write_tokens==10 && final.cost==r->usage.cost);
    assert(final.cost>0.00026699 && final.cost<0.00026701);
    chacha_message history[]={
        {.role="assistant",.tool_calls=r->choices[0].tool_calls,.tool_call_count=1,
         .encrypted_content=r->choices[0].encrypted_content,.reasoning_content=r->choices[0].reasoning_content},
        {.role="tool",.content="answer",.tool_call_id="abc"}};
    chacha_request replay={.model="gemini-helium",.messages=history,.message_count=2};
    responses[0]=JSON("ok");
    chacha_result_free(run(cl,&replay));
    assert(strstr(payload,"\"encrypted_content\":\"new\"") && strstr(payload,"\"reasoning_content\":\"think\""));
    assert(strstr(payload,"\"tool_call_id\":\"abc\"") && strstr(payload,"thought_signature"));
    chacha_result_free(r);
    q.model="gpt-5.4";
    q.emulation=CHACHA_FORCE;
    q.tool_choice="required";
    responses[0]=JSON("JSON_BEGIN\\n{\\\"tools\\\":[{\\\"tool\\\":\\\"get_time\\\"}]}\\nJSON_END");
    r=run(cl,&q);
    assert(sent==1 && !events && r->emulated && r->choices[0].tool_call_count==1);
    assert(!strcmp(r->choices[0].tool_calls[0].arguments,"{}"));
    chacha_result_free(r);
    q.emulation=CHACHA_FALLBACK;
    q.tool_choice="auto";
    responses[0]=JSON("ignored");
    responses[1]=JSON("{\\\"tools\\\":[{\\\"tool\\\":\\\"missing\\\"}]}");
    responses[2]=BODY "data: {\"choices\":[{\"delta\":{\"content\":\"A\"},\"finish_reason\":\"stop\"}]" USE "}\n\ndata: [DONE]\n\n";
    r=run(cl,&q);
    assert(sent==3 && events==2 && r->dropped_unknown_tools && final.total_tokens==3);
    assert(r->usage.total_tokens==3 && r->usage.cost==final.cost && final.cost>0.00000749 && final.cost<0.00000751);
    chacha_result_free(r);
    chacha_usage u={.prompt_tokens=272000};
    assert(chacha_estimate(NULL,"gpt-5.4",&u) && u.cost==0.68);
    ++u.prompt_tokens;
    assert(chacha_estimate(NULL,"gpt-5.4",&u) && u.cost>1.36);
    assert(chacha_estimate("deepseek_cn","deepseek-v4.1-flash",&u) && !strcmp(u.currency,"CNY"));
    assert(!chacha_estimate(NULL,"unlisted",&u) && !u.currency);
    chacha_client_free(cl);
    puts("tools, replay, emulation and pricing OK");
}
