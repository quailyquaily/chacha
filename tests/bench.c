#include "internal.h"
#include <assert.h>
#include <time.h>

static char input[65536], expected[4096];
static size_t bytes, text_len, events;

static int receive(void *ctx, const chacha_event *ev) {
    (void)ctx;
    if (ev->done) assert(!strcmp(ev->finish_reason,"stop"));
    else events++;
    return 0;
}

static int exchange(call *c, const char *wire, size_t n) {
    (void)wire;
    (void)n;
    const char header[]="HTTP/1.1 200 OK\r\n\r\n";
    assert(!http_feed(c,header,sizeof(header)-1));
    return http_feed(c,input,bytes);
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return ts.tv_sec+ts.tv_nsec*1e-9;
}

int main(int argc,char **argv) {
    assert(argc==3);
    FILE *f=fopen(argv[1],"rb");
    assert(f);
    bytes=fread(input,1,sizeof(input),f);
    fclose(f);
    f=fopen(argv[2],"rb");
    assert(f);
    text_len=fread(expected,1,sizeof(expected),f);
    fclose(f);
    chacha_client *cl=chacha_client_new(NULL,NULL);
    assert(cl);
    cl->exchange=exchange;
    chacha_message m={.role="user",.content="hello"};
    chacha_request req={.model="demo",.messages=&m,.message_count=1,.on_stream=receive};
    for (int round=0;round<5;round++) for (int drop=0;drop<=1;drop++) {
        req.options.discard_raw=drop;
        double start=now(),elapsed;
        size_t count=0, retained=0;
        do {
            events=0;
            chacha_result *r=chacha_chat(cl,&req,NULL);
            assert(r && r->text_len==text_len && !memcmp(r->text,expected,text_len) && events==128);
            assert(r->raw_count==(drop?0:129));
            if (!count) for (size_t j=0;j<r->raw_count;j++) retained+=strlen(r->raw[j]);
            chacha_result_free(r);
            ++count;
            elapsed=now()-start;
        } while (elapsed<1.0);
        printf("discard_raw=%d %.2f us/op  %zu raw JSON bytes/result\n",drop,elapsed*1e6/count,retained);
    }
    chacha_client_free(cl);
}
