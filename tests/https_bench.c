#include <chacha/chacha.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static long long clock_us(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock,&t);
    return (long long)t.tv_sec*1000000+t.tv_nsec/1000;
}

typedef struct { long long first; int count; } timing;
static int receive(void *ctx,const chacha_event *ev) {
    timing *t=ctx;
    if (ev->text_len && !t->count++) t->first=clock_us(CLOCK_MONOTONIC);
    return 0;
}

int main(int argc,char **argv) {
    assert(argc==2);
    chacha_config cfg={.api_key="local",.base_url=argv[1]};
    chacha_client *client=chacha_client_new(&cfg,NULL);
    assert(client);
    chacha_message message={.role="user",.content="hello"};
    for (int i=0;i<55;i++) {
        timing t={0};
        chacha_request q={.model="demo",.messages=&message,.message_count=1,.context=&t,.on_stream=receive};
        long long start=clock_us(CLOCK_MONOTONIC),cpu=clock_us(CLOCK_PROCESS_CPUTIME_ID);
        chacha_result *r=chacha_chat(client,&q,NULL);
        assert(r && r->text_len==608 && t.count==128);
        chacha_result_free(r);
        if (i>=5) printf("%lld %lld %lld\n",t.first-start,clock_us(CLOCK_MONOTONIC)-start,clock_us(CLOCK_PROCESS_CPUTIME_ID)-cpu);
    }
    chacha_client_free(client);
    return 0;
}
