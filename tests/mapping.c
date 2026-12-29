#include "internal.h"
#include <assert.h>

static int callback(void *ctx, const chacha_event *ev) {
    if (ev->done) *(bool *)ctx=true;
    return 0;
}

static int capture(call *c, const char *wire, size_t n) {
    (void)n;
    if (!c->req->on_stream) puts(strstr(wire,"\r\n\r\n")+4);
    const char *file=c->req->on_stream ? "tests/fixtures/chat.sse" : "tests/fixtures/chat.json";
    char data[2048]="HTTP/1.1 200 OK\r\n\r\n";
    size_t pos=strlen(data);
    FILE *fp=fopen(file,"rb");
    assert(fp);
    pos+=fread(data+pos,1,sizeof(data)-pos,fp);
    fclose(fp);
    int rc=http_feed(c,data,pos);
    return rc ? rc : http_eof(c);
}

int main(void) {
    chacha_client *cl=chacha_client_new(NULL,NULL);
    assert(cl);
    cl->exchange=capture;
    char row[4096];
    chacha_message msg={.role="user",.content="hello"};
    double temp=0, top=0.8, pen=0.2;
    int tokens=256;
    while (fgets(row,sizeof(row),stdin)) {
        char *model=strchr(row,' '), *raw=strchr(model+1,' ');
        *model++=0;
        *raw++=0;
        char *original=strdup(raw);
        chacha_request req={.provider=row,.model=model,.messages=&msg,.message_count=1,
            .options={.temperature=&temp,.top_p=&top,.presence_penalty=&pen,.frequency_penalty=&pen,
                      .max_tokens=&tokens,.reasoning_effort="high",.raw_json=raw}};
        chacha_error err;
        chacha_result *result=chacha_chat(cl,&req,&err);
        if (result) {
            assert(!strcmp(result->text,"你好!") && result->usage.total_tokens==10);
            chacha_result_free(result);
            bool done=false;
            req.context=&done;
            req.on_stream=callback;
            result=chacha_chat(cl,&req,&err);
            assert(result && done && !strcmp(result->text,"你好!") && result->raw_count==5);
            chacha_result_free(result);
        } else {
            assert(err.code==CHACHA_CONFIG);
            puts("ERROR");
        }
        assert(!strcmp(raw,original));
        free(original);
    }
    chacha_client_free(cl);
}
