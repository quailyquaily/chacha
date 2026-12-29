#include "internal.h"
#include <assert.h>

#define OK "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"
static const char *reply, *second;
static char wire[16384],data[8192];
static size_t bytes,done;
static const char *dir;

static int exchange(call *c,const char *s,size_t len) {
    assert(len<sizeof(wire));
    memcpy(wire,s,len);
    wire[len]=0;
    const char *p=c->pages ? second:reply;
    assert(p);
    while (*p) {
        int rc=http_feed(c,p++,1);
        if (rc) return rc;
    }
    return http_eof(c);
}

static void fixture(const char *name) {
    FILE *f=fopen(name,"rb");
    assert(f);
    strcpy(data,OK);
    size_t n=fread(data+strlen(OK),1,sizeof(data)-strlen(OK)-1,f);
    assert(feof(f));
    data[strlen(OK)+n]=0;
    fclose(f);
    reply=data;
}

static void record(const char *name,bool headers) {
    if (!dir) return;
    char path[4096];
    snprintf(path,sizeof(path),"%s/%s",dir,name);
    FILE *f=fopen(path,"wb");
    assert(f);
    fputs(headers ? wire:strstr(wire,"\r\n\r\n")+4,f);
    fclose(f);
}

static int collect(void *ctx,const chacha_event *e) {
    (void)ctx;
    bytes+=e->text_len;
    done+=e->done;
    return 0;
}

int main(int argc,char **argv) {
    dir=argc==2 ? argv[1]:NULL;
    chacha_error err;
    chacha_config cfg={.model="gemini-3-flash",.provider="gemini",.api_key="local"};
    chacha_client *cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    chacha_config_view view=chacha_get_config(cl);
    assert(!strcmp(view.model,cfg.model) && !strcmp(view.base_url,"https://generativelanguage.googleapis.com"));
    chacha_message msgs[]={{.role="system",.content="brief"},{.role="user",.content="hello"},
        {.role="assistant"},{.role="tool",.content="found",.tool_call_id="call_3|ts:c2ln"}};
    chacha_tool tool={.name="lookup",.description="desc",.parameters_json="{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"}},\"additionalProperties\":false}"};
    chacha_request q={.messages=msgs,.message_count=2,.tools=&tool,.tool_count=1,.tool_choice="lookup",
        .options={.reasoning_details=true,.reasoning_effort="high"}};
    fixture("tests/fixtures/gemini.json");
    chacha_result *r=chacha_chat(cl,&q,&err);
    if (!r) fprintf(stderr,"%s\n",err.message);
    assert(r && !strcmp(r->text,"你好!") && !strcmp(r->finish_reason,"tool_calls"));
    assert(!strcmp(r->choices->reasoning_content,"plan") && r->usage.completion_tokens==5 && r->usage.cached_tokens==2);
    assert(r->choices->tool_call_count==1 && !strcmp(r->choices->tool_calls->id,"call_3|ts:c2ln"));
    assert(strstr(wire,"/v1beta/models/gemini-3-flash:generateContent ") && strstr(wire,"x-goog-api-key: local"));
    record("gemini",false);
    msgs[2].tool_calls=r->choices->tool_calls;
    msgs[2].tool_call_count=1;
    q.message_count=4;
    q.on_stream=collect;
    fixture("tests/fixtures/gemini.sse");
    chacha_result *stream=chacha_chat(cl,&q,&err);
    assert(stream && done==1 && bytes==strlen("你好!") && !strcmp(stream->text,r->text));
    assert(!strcmp(stream->choices->tool_calls->id,r->choices->tool_calls->id) && stream->usage.total_tokens==10);
    assert(strstr(wire,"streamGenerateContent?alt=sse") && strstr(wire,"thoughtSignature"));
    record("gemini-replay",false);
    chacha_result_free(stream);
    reply=OK "{\"totalTokens\":7}";
    uint64_t count;
    assert(chacha_count_tokens(cl,&q,&count,&err) && count==7 && strstr(wire,":countTokens "));
    record("gemini-count",false);
    reply=OK "data: {\"candidates\":[{\"finishReason\":\"STOP\"}]}\n\n"
             "data: {\"usageMetadata\":{\"totalTokenCount\":15}}\n\ndata: [DONE]\n\n";
    stream=chacha_chat(cl,&q,&err);
    assert(stream && stream->usage.total_tokens==15 && done==2);
    chacha_result_free(stream);
    done=0;
    reply=OK "data: {\"candidates\":[{}]}\n\n";
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_PROTOCOL && done==0);
    reply=OK "{\"models\":[{\"name\":\"models/first\",\"inputTokenLimit\":128}],\"nextPageToken\":\"a+b\"}";
    second=OK "{\"models\":[{\"name\":\"models/second\"}]}";
    chacha_models *list=chacha_list_models(cl,NULL,&err);
    assert(list && list->count==2 && !strcmp(list->items[1].id,"second") && list->items->input_token_limit==128);
    assert(strstr(wire,"pageToken=a%2Bb"));
    chacha_models_free(list);
    chacha_result_free(r);
    chacha_client_free(cl);

    cfg=(chacha_config){.provider="cloudflare",.api_key="local",.cloudflare_account_id="acct"};
    cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    q=(chacha_request){.model="@cf/example",.messages=msgs,.message_count=2,.tools=&tool,.tool_count=1,.tool_choice="lookup"};
    chacha_tool_call old={.id="old",.name="lookup",.arguments="{\"x\":1}"};
    msgs[2].tool_calls=&old;
    msgs[3].tool_call_id="old";
    q.message_count=4;
    fixture("tests/fixtures/cloudflare.json");
    r=chacha_chat(cl,&q,&err);
    assert(r && !strcmp(r->text,"你好!") && r->usage.total_tokens==10);
    assert(strstr(wire,"/client/v4/accounts/acct/ai/run/@cf/example "));
    record("cloudflare",false);
    chacha_result_free(r);
    q.model="@cf/openai/gpt-oss-20b";
    reply=OK "{\"success\":true,\"result\":{\"status\":\"incomplete\",\"output\":[{\"type\":\"function_call\",\"call_id\":\"id1\",\"name\":\"lookup\",\"arguments\":\"{}\"}]}}";
    r=chacha_chat(cl,&q,&err);
    assert(r && !strcmp(r->finish_reason,"incomplete") && r->choices->tool_call_count==1);
    record("cloudflare-oss",false);
    chacha_result_free(r);
    q.on_stream=collect;
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_UNSUPPORTED);
    reply=OK "{\"success\":true,\"result\":[{\"id\":\"id1\",\"name\":\"@cf/one\"}]}";
    second=OK "{\"success\":true,\"result\":[]}";
    list=chacha_list_models(cl,NULL,&err);
    assert(list && list->count==1 && !strcmp(list->items->id,"@cf/one") && strstr(wire,"page=2&per_page=100"));
    chacha_models_free(list);
    chacha_client_free(cl);

    cfg=(chacha_config){.provider="bedrock",.model="us.anthropic.claude-sonnet-4-6-v1:0",.aws_region="us-east-1",
        .aws_access_key_id="EXAMPLE",.aws_secret_access_key="local-secret",.aws_session_token="local-session"};
    cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    q=(chacha_request){.messages=msgs,.message_count=2,.options={.reasoning_details=true,.reasoning_effort="high"}};
    msgs[1].cache_ttl="5m";
    fixture("tests/fixtures/bedrock.json");
    r=chacha_chat(cl,&q,&err);
    if (!r) fprintf(stderr,"%s\n",err.message);
    assert(r && !strcmp(r->text,"你好!") && r->usage.total_tokens==10 && r->usage.cache_write_tokens==1);
    assert(strstr(wire,"v1%3A0/invoke ") && strstr(wire,"X-Amz-Security-Token: local-session"));
    record("bedrock",true);
    chacha_result_free(r);
    reply=OK "{\"inputTokens\":8}";
    assert(chacha_count_tokens(cl,&q,&count,&err) && count==8 && strstr(wire,"/count-tokens "));
    record("bedrock-count",true);
    reply="HTTP/1.1 400 Bad Request\r\n\r\n{\"message\":\"CountTokens is not supported\"}";
    assert(!chacha_count_tokens(cl,&q,&count,&err) && err.code==CHACHA_UNSUPPORTED);
    q.on_stream=collect;
    reply=OK "invalidframe";
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_PROTOCOL && done==0);
    record("bedrock-stream",true);
    chacha_client_free(cl);
    // Image and cache formats differ even for models that accept the same text.
    cfg=(chacha_config){.provider="anthropic",.api_key="local"};
    cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=exchange;
    chacha_message image={.role="user",.content="describe",.image_base64="QUJD",.image_mime_type="image/png",.cache_ttl="1h"};
    tool.cache_ttl="5m";
    q=(chacha_request){.model="claude-sonnet-4-6",.messages=&image,.message_count=1,.tools=&tool,.tool_count=1};
    reply=OK "{\"content\":[],\"stop_reason\":\"end_turn\"}";
    r=chacha_chat(cl,&q,&err);
    assert(r && strstr(wire,"\"media_type\":\"image/png\"") && strstr(wire,"\"ttl\":\"1h\"") && strstr(wire,"\"ttl\":\"5m\""));
    chacha_result_free(r);
    q.provider="gemini";
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_CONFIG);
    image.cache_ttl=tool.cache_ttl=NULL;
    reply=OK "{\"candidates\":[{\"finishReason\":\"STOP\"}]}";
    q.model="gemini-2.5-flash";
    q.options.reasoning_effort="low";
    r=chacha_chat(cl,&q,&err);
    assert(r && strstr(wire,"inlineData") && strstr(wire,"\"thinkingBudget\":4096"));
    chacha_result_free(r);
    chacha_tool_call missing={.id="call_1",.name="lookup",.arguments="{}"};
    chacha_message previous={.role="assistant",.tool_calls=&missing,.tool_call_count=1};
    q.messages=&previous;
    assert(!chacha_chat(cl,&q,&err) && err.code==CHACHA_CONFIG);
    missing.id="call_1|ts:c2ln";
    r=chacha_chat(cl,&q,&err);
    assert(r && strstr(wire,"\"thoughtSignature\":\"sig\""));
    chacha_result_free(r);
    q=(chacha_request){.model="gpt-5.4",.provider="openai_resp",.messages=&image,.message_count=1};
    reply=OK "{\"output\":[],\"status\":\"completed\"}";
    r=chacha_chat(cl,&q,&err);
    assert(r && strstr(wire,"input_image") && strstr(wire,"data:image/png;base64,QUJD"));
    chacha_result_free(r);
    q.messages=NULL;
    q.message_count=0;
    q.options.raw_json="{\"input\":[{\"type\":\"reasoning\",\"encrypted_content\":\"opaque\",\"summary\":[]}]}";
    r=chacha_chat(cl,&q,&err);
    assert(r && strstr(wire,"\"encrypted_content\":\"opaque\""));
    chacha_result_free(r);
    q.provider="openai_codex";
    q.options.raw_json="{\"input\":\"hello\",\"response_format\":\"json_object\",\"temperature\":1,\"prompt_cache_retention\":\"24h\"}";
    r=chacha_chat(cl,&q,&err);
    assert(r && strstr(wire,"Return the response as JSON.") && !strstr(wire,"temperature") && !strstr(wire,"retention"));
    chacha_result_free(r);
    q=(chacha_request){.model="MiniMax-M4",.provider="minimax",.messages=msgs,.message_count=2,
        .options={.reasoning_effort="none",.raw_json="{\"thinking_type\":\"disabled\"}"}};
    reply=OK "{\"content\":[],\"stop_reason\":\"end_turn\"}";
    r=chacha_chat(cl,&q,&err);
    assert(r && !strstr(wire,"disabled") && !strstr(wire,"effort"));
    chacha_result_free(r);
    chacha_client_free(cl);
    puts("Gemini, Cloudflare and Bedrock OK");
}
