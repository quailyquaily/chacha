#include "chacha/chacha.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    static const struct {
        const char *provider,*currency,*models;
        uint64_t limit;
        double a,b,c,d;
    } prices[]={
#include "rates.inc"
    };
    for (size_t i=0;i<sizeof(prices)/sizeof(*prices);i++) {
        char *names=strdup(prices[i].models);
        for (char *p=strtok(names,"|");p;p=strtok(NULL,"|")) {
            for (int j=0;j<4;++j) {
                chacha_usage u={.prompt_tokens=prices[i].limit?prices[i].limit+(j==3):120,
                    .completion_tokens=37,.cached_tokens=j==1?10:0,.cache_write_tokens=j==2?5:0};
                chacha_estimate(prices[i].provider,p,&u);
                printf("%s %s %llu %llu %llu %s %.12f\n",prices[i].provider,p,
                    (unsigned long long)u.prompt_tokens,(unsigned long long)u.cached_tokens,
                    (unsigned long long)u.cache_write_tokens,u.currency?u.currency:"-",u.cost);
            }
        }
        free(names);
    }
}
