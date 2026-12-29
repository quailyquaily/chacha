#include "services.h"
#include <assert.h>
#include <math.h>
#include <unistd.h>

static const char *reply,*path,*needle;
static int calls;
static FILE *records;
static char captured[4096],request_path[1024];
static chacha_error err;
static chacha_output out;
static const unsigned char binary[]={0,1,255,0};
static const chacha_file file={"a.wav","audio/wav",binary,sizeof(binary)};

static int mock(call *c,const char *wire,size_t len) {
    calls++;
    assert(strstr(wire,path) && strstr(wire,needle));
    const char *body=strstr(wire,"\r\n\r\n")+4;
    size_t bytes=len-(body-wire);
    if (records && c->service && c->service->job->operation==CHACHA_EVALUATE) {
        assert(bytes<sizeof(captured));
        memcpy(captured,body,bytes);
        captured[bytes]=0;
        assert(sscanf(wire,"POST %1023s",request_path)==1);
    }
    if (c->service && c->service->multipart) {
        size_t n;
        char buf[8192];
        bool found=false;
        do {
            if (svc_next(c->service,buf,sizeof(buf),&n)) return -1;
            bytes+=n;
            if (n==4 && !memcmp(buf,binary,4)) found=true;
        } while (n);
        assert(found);
    }
    assert(bytes==strtoul(strstr(wire,"Content-Length: ")+16,NULL,10));
    const char *response=reply;
    if (!response) {
        if (calls==1) {
            assert(strstr(wire,"X-Api-Sequence: -1"));
            path="/query ";
            needle="\r\n\r\n{}";
            response="X-Api-Status-Code: 20000000\r\n\r\n{}";
        } else {
            assert(!strstr(wire,"X-Api-Sequence"));
            response=calls==2 ? "X-Api-Status-Code: 20000001\r\n\r\n{}":
                "X-Api-Status-Code: 20000000\r\n\r\n{\"audio_info\":{\"duration\":4500},\"result\":{\"text\":\"ok\",\"utterances\":[{\"start_time\":500,\"end_time\":1500,\"text\":\"ok\"}]}}";
        }
    }
    const char *status="HTTP/1.1 200 OK\r\n";
    assert(!http_feed(c,status,strlen(status)));
    while (*response) {
        int rc=http_feed(c,response++,1);
        if (rc) return rc;
    }
    return http_eof(c);
}

static void check(const char *provider,chacha_job job,const char *endpoint,const char *contains,const char *response,chacha_code expected) {
    chacha_output_free(&out);
    chacha_config cfg={.provider=provider,.api_key="test",.cloudflare_account_id="acct"};
    chacha_client *cl=chacha_client_new(&cfg,&err);
    assert(cl);
    cl->exchange=mock;
    path=endpoint;
    needle=contains;
    reply=response;
    calls=0;
    bool ok=chacha_run(cl,&job,&out,&err);
    if (err.code!=expected) fprintf(stderr,"raw %s\n",out.raw ?: "null");
    if (err.code!=expected || ok!=(expected==0)) fprintf(stderr,"%s %s got %d %s\n",provider,endpoint,err.code,err.message);
    assert(err.code==expected && ok==(expected==0));
    if (records && ok && job.operation==CHACHA_EVALUATE && !out.emulated) {
        fprintf(records,"{\"provider\":\"%s\",\"model\":\"%s\",\"path\":\"%s\",\"input\":%s,\"wire\":%s,\"reply\":%s,\"answers\":%s}\n",
            provider,job.model,request_path,job.input_json,captured,out.raw,out.json);
    }
    chacha_client_free(cl);
}

#define JSON "Content-Type: application/json\r\n\r\n"
#define BOOLQ "{\"state\":{\"x\":1},\"questions\":{\"b\":{\"kind\":\"boolean\",\"instructions\":\"yes?\"}}}"
#define MINI "data: {\"base_resp\":{\"status_code\":0},\"data\":{\"status\":1,\"audio\":\"0001ff00\"}}\n\n"
static int stop(void *ctx,const void *data,size_t len) {
    assert(len==4 && !memcmp(data,binary,4));
    return 19;
}

static void offline(void) {
    chacha_job q={.operation=CHACHA_EVALUATE,.model="gpt-6-luna",.input_json=BOOLQ,.emulation=CHACHA_FALLBACK};
    check("openai",q,"/v1/decisions","predicate",JSON "{\"model\":\"gpt-6-luna\",\"usage\":{\"input_tokens\":100,\"output_tokens\":0},\"answers\":[{\"name\":\"b\",\"type\":\"predicate\",\"probability\":0.8}]}",0);
    assert(strstr(out.json,"probability_true") && fabs(out.usage.cost-.00001)<1e-10);
    check("openai",q,"/decisions","predicate",JSON "{\"model\":\"gpt-6-luna\",\"usage\":{\"input_tokens\":100,\"output_tokens\":0},\"answers\":[]}",CHACHA_PROTOCOL);
    assert(calls==1 && out.usage.prompt_tokens==100);
    q.emulation=CHACHA_FORCE;
    check("openai",q,"/chat/completions","additionalProperties",JSON "{\"model\":\"x\",\"choices\":[{\"index\":0,\"message\":{\"content\":\"{\\\"b\\\":true}\"},\"finish_reason\":\"stop\"}]}",0);
    assert(out.emulated && strstr(out.json,"boolean_value"));
    check("openai",q,"/chat/completions","additionalProperties",JSON "{\"choices\":[{\"index\":0,\"message\":{\"content\":\"{\\\"b\\\":true,\\\"b\\\":false}\"},\"finish_reason\":\"stop\"}]}",CHACHA_PROTOCOL);
    q.emulation=CHACHA_OFF;
    q.model="gemini-decision-2";
    check("gemini",q,"/v1beta/decisions","x-goog-api-key",JSON "{\"usage\":{\"total_input_tokens\":42},\"answers\":{\"b\":{\"type\":\"noul\",\"noul\":0.25,\"confidence\":0.75}}}",0);
    q.model="jev-preview";
    q.input_json="{\"state\":\"a\",\"questions\":{\"x\":{\"kind\":\"score\",\"instructions\":\"rate\",\"levels\":[\"bad\",\"good\"]}}}";
    check("typesafe",q,"/v1/systemone","criteria",JSON "{\"model\":\"jev-preview\",\"usage\":{},\"answers\":{\"x\":{\"type\":\"score\",\"score\":0.9,\"confidence\":0.9,\"legend\":{\"0\":\"bad\",\"1\":\"good\"},\"probabilities\":{\"0\":0.1,\"1\":0.9}}}}",0);
    assert(strstr(out.json,"score_value"));
    q.model="gemini-decision-1";
    check("gemini",q,"/decisions","criteria",JSON "{\"usage\":{},\"answers\":{\"x\":{\"type\":\"score\",\"score\":0.2,\"confidence\":0.9,\"probabilities\":{\"0\":0.1,\"1\":0.9}}}}",CHACHA_PROTOCOL);
    q.model="gpt-6-luna";
    q.input_json="{\"state\":\"a\",\"questions\":{\"x\":{\"kind\":\"choice\",\"instructions\":\"pick\",\"options\":{\"b\":null,\"a\":\"A\"}}}}";
    check("openai",q,"/decisions","\"choices\":[{\"value\":\"a\"",JSON "{\"model\":\"gpt-6-luna\",\"usage\":{},\"answers\":[{\"name\":\"x\",\"type\":\"choice\",\"choice\":\"a\",\"confidence\":0.75,\"probabilities\":[{\"value\":\"a\",\"probability\":0.75},{\"value\":\"b\",\"probability\":0.25}]}]}",0);
    q=(chacha_job){.operation=CHACHA_EMBEDDING,.model="embed",.input_json="{\"input\":[\"x\",\"y\"]}"};
    check("openai",q,"/embeddings","encoding_format",JSON "{\"data\":[{\"index\":1,\"embedding\":\"AACAPwAAAMA=\"},{\"index\":0,\"embedding\":[3,4]}]}",0);
    assert(out.dimensions==2 && out.embedding_count==2 && out.vectors[0]==3 && out.vectors[3]==-2);
    check("jina",q,"/v1/embeddings","text-matching",JSON "{\"data\":[{\"index\":0,\"embedding\":[1]},{\"index\":0,\"embedding\":[2]}]}",CHACHA_PROTOCOL);
    check("gemini",q,":batchEmbedContents","models/embed",JSON "{\"embeddings\":[{\"values\":[1]},{\"values\":[2]}]}",0);
    check("cloudflare",q,"/accounts/acct/ai/run/embed","\"text\"",JSON "{\"success\":true,\"result\":{\"data\":[[1],[2]]}}",0);
    q.operation=CHACHA_RERANK;
    q.input_json="{\"query\":\"x\",\"documents\":[\"x\"]}";
    check("jina",q,"/v1/rerank","return_documents",JSON "{\"results\":[{\"index\":0,\"relevance_score\":1}]}",0);
    q.operation=CHACHA_CLASSIFY;
    q.input_json="{\"labels\":[\"yes\",\"no\"],\"input\":[{\"image\":\"x\"}]}";
    check("jina",q,"/v1/classify","labels",JSON "{\"data\":[{\"index\":0,\"prediction\":\"yes\",\"score\":1}]}",0);
    q=(chacha_job){.operation=CHACHA_IMAGE,.model="gpt-image-1",.input_json="{\"prompt\":\"cat\"}"};
    check("openai",q,"/images/generations","1024x1024",JSON "{\"data\":[{\"b64_json\":\"AAH/AA==\"}],\"usage\":{\"input_tokens\":10,\"output_tokens\":10}}",0);
    assert(out.assets[0].size==4 && !memcmp(out.assets[0].data,binary,4) && fabs(out.usage.cost-.00045)<1e-10);
    check("cloudflare",q,"/ai/run/","prompt",JSON "{\"success\":true,\"result\":{\"image\":\"AAH/AA==\"}}",0);
    q.model="imagen-4";
    check("gemini",q,":predict","instances",JSON "{\"predictions\":[{\"bytesBase64Encoded\":\"AAH/AA==\",\"mimeType\":\"image/png\"}]}",0);
    q.operation=CHACHA_EDIT_IMAGE;
    const chacha_file pic={"a.png","image/png",binary,sizeof(binary)};
    q.files=&pic;
    q.file_count=1;
    q.model="gemini-3-pro-image";
    check("gemini",q,":generateContent","inlineData",JSON "{\"usageMetadata\":{\"promptTokenCount\":10,\"candidatesTokenCount\":10,\"thoughtsTokenCount\":5},\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"cat\"},{\"inlineData\":{\"data\":\"AAH/AA==\",\"mimeType\":\"image/png\"}}]}}]}",0);
    assert(EQ(out.text,"cat") && out.usage.completion_tokens==15 && fabs(out.usage.cost-.00128)<1e-10);
    q.model="gpt-image-1";
    check("openai",q,"/images/edits","multipart/form-data",JSON "{\"data\":[{\"url\":\"https://example.org/x\"}]}",0);
    q.files=&file;
    q.operation=CHACHA_AUDIO;
    q.input_json="{}";
    q.model="whisper-1";
    check("openai",q,"/audio/transcriptions","multipart/form-data",JSON "{\"text\":\"ok\",\"duration\":10}",0);
    assert(fabs(out.usage.cost-.001)<1e-10);
    check("cloudflare",q,"/ai/run/","AAH/AA==",JSON "{\"success\":true,\"result\":{\"text\":\"ok\"}}",0);
    q.model=NULL;
    check("doubao_speech",q,"/recognize/flash","auc_turbo","X-Api-Status-Code: 20000000\r\n\r\n{\"result\":{\"text\":\"ok\"}}",0);
    q.operation=CHACHA_AUDIO_TASK;
    check("minimax",q,"POST /v1/speech_to_text","verbose_json",JSON "{\"text\":\"ok\",\"duration\":6,\"base_resp\":{\"status_code\":0}}",0);
    q.file_count=0;
    q.input_json="{\"url\":\"https://example.org/song.wav\"}";
    q.poll_ms=1;
    check("doubao_speech",q,"/submit","volc.seedasr.auc",NULL,0);
    assert(calls==3 && out.task_status==20000000 && strlen(out.task_id)==36 && strstr(out.json,"1.5") && EQ(out.usage.currency,"CNY") && fabs(out.usage.cost-.001)<1e-10);
    check("doubao_speech",q,"/submit","volc.seedasr.auc","X-Api-Status-Code: 20000003\r\n\r\n{}",CHACHA_PROTOCOL);
    q=(chacha_job){.operation=CHACHA_SPEECH,.input_json="{\"input\":\"hello\",\"voice\":\"v\"}"};
    check("minimax",q,"POST /v1/t2a_v2","exclude_aggregated_audio",JSON MINI "data: {\"base_resp\":{\"status_code\":0},\"data\":{\"status\":2},\"extra_info\":{\"usage_characters\":5}}\n",0);
    assert(out.assets[0].size==4 && fabs(out.usage.cost-.0005)<1e-10);
    check("doubao_speech",q,"/v/streaming","model_id",JSON "{\"event\":\"audio\",\"audio\":\"AAH/AA==\"}\n{\"event\":\"final\",\"is_final\":true}",0);
    check("minimax",q,"/t2a_v2","stream",JSON MINI,CHACHA_PROTOCOL);
    q.on_audio=stop;
    check("minimax",q,"/t2a_v2","stream",JSON MINI,CHACHA_CALLBACK);
    assert(err.callback_code==19);
    chacha_output_free(&out);
    puts("M4 offline services passed");
}

static size_t read_chunk(void *ctx,void *dst,size_t cap) {
    size_t *pos=ctx;
    size_t n=cap>997 ? 997:cap;
    for (size_t i=0;i<n;i++) ((unsigned char *)dst)[i]=(*pos)++%251;
    return n;
}

static void prices(FILE *dest) {
    static const struct {
        const char *kind,*provider,*model,*currency;
        double text,media,ct,cm,to,mo,seconds,characters;
    } rows[]={
#include "service_rates.inc"
    };
    for (size_t i=0;i<sizeof(rows)/sizeof(*rows);i++) {
        const typeof(*rows) *r=&rows[i];
        chacha_job job={.operation=EQ(r->kind,"image") ? CHACHA_IMAGE:EQ(r->kind,"audio") ? CHACHA_AUDIO:CHACHA_EVALUATE};
        chacha_output output={.usage={.present=true}};
        service s={.route={.host="example.org"},.provider=r->provider,.model=r->model,.job=&job,.out=&output};
        const char *kind=r->kind;
        if (r->seconds) {
            output.seconds=12.5;
            kind="duration";
        } else if (r->characters) {
            output.characters=117;
            kind="characters";
        } else {
            s.text_in=120;
            s.text_out=37;
            if (job.operation!=CHACHA_EVALUATE) {
                s.media_in=30;
                if (r->mo) s.media_out=13;
                if (r->ct) s.cached_text=10;
                if (r->cm) s.cached_media=5;
                if (job.operation==CHACHA_IMAGE && !r->to) {
                    s.media_out=50;
                    s.text_out=0;
                }
            }
            output.usage.prompt_tokens=s.text_in+s.media_in;
            output.usage.completion_tokens=s.text_out+s.media_out;
            output.usage.total_tokens=output.usage.prompt_tokens+output.usage.completion_tokens;
        }
        svc_price(&s);
        assert(output.usage.currency);
        fprintf(dest,"%s %s %s %zu %zu %zu %zu %zu %zu %s %.12f\n",kind,s.provider,s.model,
            (size_t)s.text_in,(size_t)s.media_in,(size_t)s.cached_text,(size_t)s.cached_media,
            (size_t)s.text_out,(size_t)s.media_out,output.usage.currency,output.usage.cost);
    }
}

int main(int argc,char **argv) {
    if (argc==3 && EQ(argv[1],"prices")) {
        FILE *f=fopen(argv[2],"w");
        assert(f);
        prices(f);
        return fclose(f);
    }
    if (argc<=2) {
        if (argc==2) { records=fopen(argv[1],"w"); assert(records); }
        offline();
        if (records) fclose(records);
        return 0;
    }
    bool ws=EQ(argv[1],"ws"),upload=EQ(argv[1],"upload"),cancel=EQ(argv[1],"cancel");
    chacha_config cfg={.provider=ws || upload ? "openai":"doubao_speech",.api_key="local",
        .ca_file="ca.pem",.base_url=argv[2],.timeout_ms=ws || upload || cancel ? 3000:550};
    chacha_client *cl=chacha_client_new(&cfg,&err);
    assert(cl);
    size_t pos=0;
    int fd=0;
    chacha_file f={.size=70001,.read=read_chunk,.context=&pos,.filename="test.wav",.mime_type="audio/wav"};
    chacha_job q={.operation=CHACHA_AUDIO_TASK,.input_json="{\"url\":\"https://example.org/file.wav\"}",.poll_ms=350};
    if (cancel) q.cancel_fd=&fd;
    if (ws) q=(chacha_job){.operation=CHACHA_SPEECH,.model="gpt-realtime-2.1-mini",.input_json="{\"input\":\"test\"}"};
    if (upload) q=(chacha_job){.operation=CHACHA_AUDIO,.model="whisper-1",.input_json="{}",.files=&f,.file_count=1};
    bool ok=chacha_run(cl,&q,&out,&err);
    if (ok!=(ws || upload)) fprintf(stderr,"%s %d %s\n",argv[1],err.code,err.message);
    if (ws) {
        assert(ok && out.asset_count==1 && out.assets[0].size==48 && out.assets[0].data[40]==4);
        assert(!memcmp(out.assets[0].data+44,binary,4) && out.usage.cost>0);
    } else if (upload) assert(ok && pos==f.size && EQ(out.text,"ok"));
    else assert(!ok && err.code==(cancel ? CHACHA_CANCELLED:CHACHA_TIMEOUT) && out.task_status==20000002);
    chacha_output_free(&out);
    chacha_client_free(cl);
    return 0;
}
