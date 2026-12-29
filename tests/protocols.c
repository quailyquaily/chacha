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
    if (c->models && c->pages) reply=JSON "{\"data\":[{\"id\":\"two\"}]}";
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


static int ant_collect(void *ctx,const chacha_event *ev) {
    (void)ctx;
    bytes+=ev->text_len;
    if (ev->done) {
        assert(ev->usage.prompt_tokens==6 && ev->usage.total_tokens==10);
        done++;
    }
    if (ev->reasoning_delta) assert(!strcmp(ev->reasoning_delta,"plan"));
    if (ev->tool_delta) arguments+=strlen(ev->tool_delta->arguments);
    return 0;
}

static void anthropic(FILE *out) {
    chacha_config cfg={.provider="anthropic",.api_key="local"};
    chacha_error err;
    chacha_client *cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    chacha_message msgs[]={{.role="system",.content="brief"},{.role="user",.content="hello"},
        {.role="assistant"},{.role="tool",.tool_call_id="t1",.content="found",.cache_breakpoint=true}};
    chacha_tool tool={.name="lookup",.description="desc"};
    chacha_request q={.model="claude-sonnet-4-6",.messages=msgs,.message_count=2,.tools=&tool,.tool_count=1,
        .tool_choice="auto",.options={.reasoning_effort="high",.reasoning_details=true,
        .raw_json="{\"disable_parallel_tool_use\":true,\"top_k\":5}"}};
    bytes=done=arguments=0;
    for (int stream=0;stream<=1;stream++) {
        strcpy(fixture,stream ? SSE:JSON);
        size_t start=strlen(fixture);
        FILE *f=fopen(stream ? "tests/fixtures/anthropic.sse":"tests/fixtures/anthropic.json","rb");
        assert(f);
        size_t n=fread(fixture+start,1,sizeof(fixture)-start-1,f);
        assert(feof(f));
        fclose(f);
        fixture[start+n]=0;
        reply=fixture;
        q.on_stream=stream ? ant_collect:NULL;
        chacha_result *r=chacha_chat(cl,&q,&err);
        if (!r) fprintf(stderr,"%s\n",err.message);
        assert(r && !strcmp(r->text,"你好!") && !strcmp(r->finish_reason,"tool_calls"));
        assert(!strcmp(r->id,"msg_1") && r->usage.total_tokens==10 && r->usage.cached_tokens==2);
        assert(r->choices->tool_call_count==1 && !strcmp(r->choices->tool_calls->arguments,"{\"x\":1}"));
        assert(!strcmp(r->choices->reasoning_content,"plan") && !strcmp(r->choices->encrypted_content,"opaque"));
        assert(strstr(r->anthropic_content_json,"sig1") && strstr(r->anthropic_content_json,"opaque"));
        assert(strstr(wire,"POST /v1/messages ") && strstr(wire,"x-api-key: local") && !strstr(wire,"Bearer"));
        if (out) fprintf(out,"%s\n",strstr(wire,"\r\n\r\n")+4);
        if (!stream) {
            msgs[2].anthropic_content_json=strdup(r->anthropic_content_json);
            q.message_count=4;
        }
        chacha_result_free(r);
    }
    assert(done==1 && bytes==strlen("你好!") && arguments==7);
    reply=JSON "{\"input_tokens\":6}";
    uint64_t count;
    assert(chacha_count_tokens(cl,&q,&count,&err) && count==6);
    assert(strstr(wire,"/messages/count_tokens ") && !strstr(wire,"max_tokens") && !strstr(wire,"top_k"));
    if (out) fprintf(out,"%s\n",strstr(wire,"\r\n\r\n")+4);
    reply=SSE "data: {\"type\":\"message_start\",\"message\":{}}\n\n";
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_PROTOCOL && done==1);
    reply=SSE "data: {\"type\":\"error\",\"error\":{\"message\":\"bad\"}}\n\n";
    assert(!chacha_chat(cl,&q,&err) && !strcmp(err.message,"bad") && done==1);
    // Incomplete tool JSON is reportable only when the provider confirms truncation.
    reply=SSE "event: message_start\ndata: {\"message\":{\"usage\":{\"input_tokens\":6,\"output_tokens\":4}}}\n\n"
        "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"f\"}}\n\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\"}}\n\n"
        "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"max_tokens\"}}\n\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    chacha_result *shortened=chacha_chat(cl,&q,&err);
    assert(shortened && !strcmp(shortened->finish_reason,"length") && !shortened->anthropic_content_json);
    assert(!strcmp(shortened->choices->tool_calls->arguments,"{"));
    chacha_result_free(shortened);
    q.on_stream=NULL;
    reply=JSON "{\"content\":[],\"stop_reason\":\"pause_turn\"}";
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_PROTOCOL);
    free((char *)msgs[2].anthropic_content_json);
    reply=JSON "{\"data\":[{\"id\":\"one\",\"max_input_tokens\":100}],\"has_more\":true,\"last_id\":\"one&two\"}";
    chacha_models *list=chacha_list_models(cl,NULL,&err);
    assert(list && list->count==2 && list->items->input_token_limit==100);
    assert(strstr(wire,"GET /v1/models?limit=1000&after_id=one%26two ") && !strcmp(list->items[1].id,"two"));
    chacha_models_free(list);
    chacha_client_free(cl);
    puts("Anthropic messages, replay, count and pagination OK");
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
    q=(chacha_request){.model="ignored",.messages=msgs+1,.message_count=3,
        .options={.max_tokens=&max,.raw_json="{\"store\":true}",.azure_raw_json="{\"seed\":7}"}};
    reply=JSON "{\"choices\":[{\"message\":{\"content\":\"OK\"},\"finish_reason\":\"stop\"}]}";
    r=chacha_chat(cl,&q,&err);
    assert(r && !strcmp(r->text,"OK"));
    assert(strstr(wire,"POST /openai/deployments/dep/chat/completions?api-version=2024-08-01-preview "));
    assert(strstr(wire,"\r\napi-key: local\r\n") && !strstr(wire,"Bearer") && !strstr(wire,"store"));
    if (out) {
        fprintf(out,"%s\n",strstr(wire,"\r\n\r\n")+4);
    }
    anthropic(out);
    if (out) {
        fclose(out);
    }
    chacha_result_free(r);
    chacha_client_free(cl);
    puts("Responses, count, catalog and Azure OK");
}
