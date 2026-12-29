#include "internal.h"
#include <assert.h>

#define JSON "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"
#define SSE "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n"
static char wire[8192], fixture[4096];
static const char *reply;
static int done, summaries, arguments;
static size_t bytes;

static int exchange(call *c,const char *data,size_t len) {
    assert(len<sizeof(wire));
    memcpy(wire,data,len);
    wire[len]=0;
    for (const char *p=reply;*p;p++) {
        int rc=http_feed(c,p,1);
        if (rc) return rc;
    }
    return http_eof(c);
}

static int collect(void *ctx,const chacha_event *ev) {
    (void)ctx;
    bytes+=ev->text_len;
    done+=ev->done;
    summaries+=ev->reasoning_is_summary;
    if (ev->tool_delta && *ev->tool_delta->arguments) {
        assert(!strcmp(ev->tool_delta->arguments,"{}"));
        arguments++;
    }
    return 0;
}

int main(int argc,char **argv) {
    FILE *out=argc>1 ? fopen(argv[1],"w") : NULL;
    assert(argc==1 || out);
    chacha_error err;
    chacha_config cfg={.provider="openai_resp",.api_key="local"};
    chacha_client *cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    chacha_tool_call previous={.id="old",.name="lookup",.arguments="{}"};
    chacha_message msgs[]={{.role="system",.content="brief"},{.role="user",.content="hello"},
        {.role="assistant",.tool_calls=&previous,.tool_call_count=1},
        {.role="tool",.tool_call_id="old",.content="found"}};
    chacha_tool tool={.name="lookup",.description="desc",.parameters_json="{\"type\":\"object\",\"properties\":{}}"};
    int max=256;
    chacha_request q={.model="gpt-5.4",.messages=msgs,.message_count=4,.tools=&tool,.tool_count=1,
        .tool_choice="lookup",.options={.max_tokens=&max,.reasoning_effort="high",.reasoning_details=true,
        .raw_json="{\"previous_response_id\":\"r0\",\"response_format\":\"json_object\",\"verbosity\":\"high\"}"}};
    for (int stream=0;stream<=1;stream++) {
        strcpy(fixture,stream ? SSE : JSON);
        FILE *f=fopen(stream ? "tests/fixtures/response.sse":"tests/fixtures/response.json","rb");
        assert(f);
        size_t start=strlen(fixture);
        size_t n=fread(fixture+start,1,sizeof(fixture)-start-1,f);
        assert(feof(f));
        fclose(f);
        fixture[start+n]=0;
        reply=fixture;
        q.on_stream=stream ? collect : NULL;
        chacha_result *r=chacha_chat(cl,&q,&err);
        if (!r) fprintf(stderr,"%s\n",err.message);
        assert(r && !strcmp(r->id,"resp_1") && !strcmp(r->text,"你好!"));
        assert(!strcmp(r->finish_reason,"tool_calls") && r->usage.total_tokens==10 && r->usage.cached_tokens==2);
        chacha_choice *ch=r->choices;
        assert(ch->tool_call_count==1 && !strcmp(ch->tool_calls->id,"call_1") && !strcmp(ch->tool_calls->arguments,"{}"));
        assert(!strcmp(ch->reasoning_summary,"plan") && !strcmp(ch->encrypted_content,"opaque"));
        assert(strstr(wire,"POST /v1/responses HTTP/1.1"));
        if (!stream && out) fprintf(out,"%s\n",strstr(wire,"\r\n\r\n")+4);
        chacha_result_free(r);
    }
    assert(done==1 && bytes==strlen("你好!") && summaries==1 && arguments==1);
    const char *bad[]={SSE "data: [DONE]\n\n",SSE "data: {\"type\":\"response.created\"}\n\n",
        SSE "data: {\"type\":\"response.failed\"}\n\n",SSE "data: {\"type\":\"error\"}\n\n",
        SSE "data: {\"type\":\"response.incomplete\",\"response\":{\"incomplete_details\":{\"reason\":\"max_output_tokens\"}}}\n\n"};
    for (size_t i=0;i<sizeof(bad)/sizeof(*bad);i++) {
        reply=bad[i];
        assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_PROTOCOL && done==1);
    }
    assert(!strcmp(err.message,"max_output_tokens"));
    q.on_stream=NULL;
    reply=JSON "{\"id\":\"job\",\"status\":\"in_progress\",\"output\":[]}";
    chacha_result *pending=chacha_chat(cl,&q,&err);
    assert(pending && !strcmp(pending->id,"job") && !pending->finish_reason);
    chacha_result_free(pending);
    q.on_stream=collect;
    uint64_t count=0;
    reply=JSON "{\"input_tokens\":42}";
    assert(chacha_supports_count_tokens(cl,NULL) && !chacha_supports_count_tokens(cl,"azure"));
    assert(chacha_count_tokens(cl,&q,&count,&err) && count==42 && done==1);
    assert(strstr(wire,"POST /v1/responses/input_tokens ") && strstr(wire,"\"tools\"") &&
           !strstr(wire,"max_output_tokens") && !strstr(wire,"\"stream\""));
    if (out) fprintf(out,"%s\n",strstr(wire,"\r\n\r\n")+4);
    reply="HTTP/1.1 405 Method Not Allowed\r\n\r\n{}";
    assert(!chacha_count_tokens(cl,&q,&count,&err) && err.code==CHACHA_UNSUPPORTED);
    q.options.raw_json="{\"input\":\"hello\"}";
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_CONFIG);
    q.message_count=0;
    q.on_stream=NULL;
    reply=fixture;
    chacha_result *r=chacha_chat(cl,&q,&err);
    assert(r && !strcmp(r->text,"你好!"));
    chacha_result_free(r);
    reply=JSON "{\"data\":[{\"id\":\"demo\",\"token_limits\":{\"max_input_token_length\":1024}}]}";
    chacha_models *list=chacha_list_models(cl,"ark",&err);
    assert(list && list->count==1 && list->items->input_token_limit==1024 && strstr(wire,"/models HTTP/1.1"));
    chacha_models_free(list);
    reply=JSON "{\"data\":[{\"id\":\"demo\"},{}]}";
    assert(!chacha_list_models(cl,NULL,&err) && err.code==CHACHA_PROTOCOL);
    chacha_client_free(cl);

    cfg=(chacha_config){.provider="azure",.base_url="https://example.org",.api_key="local",.azure_deployment="dep"};
    cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    q=(chacha_request){.model="ignored",.messages=msgs+1,.message_count=1,
        .options={.max_tokens=&max,.raw_json="{\"store\":true}",.azure_raw_json="{\"seed\":7}"}};
    reply=JSON "{\"choices\":[{\"message\":{\"content\":\"OK\"},\"finish_reason\":\"stop\"}]}";
    r=chacha_chat(cl,&q,&err);
    assert(r && !strcmp(r->text,"OK"));
    assert(strstr(wire,"POST /openai/deployments/dep/chat/completions?api-version=2024-08-01-preview "));
    assert(strstr(wire,"\r\napi-key: local\r\n") && !strstr(wire,"Bearer") && !strstr(wire,"store"));
    if (out) {
        fprintf(out,"%s\n",strstr(wire,"\r\n\r\n")+4);
        fclose(out);
    }
    chacha_result_free(r);
    chacha_client_free(cl);
    puts("Responses, count, catalog and Azure OK");
}
