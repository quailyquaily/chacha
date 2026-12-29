#include "internal.h"
#include <strings.h>
#include <ctype.h>

typedef struct {
    const char *provider, *currency, *models;
    uint64_t limit;
    double input, output, cached, write;
} rate;

static const rate rates[] = {
#include "rates.inc"
};

static bool matches(const char *names, const char *model, size_t len) {
    while (*names) {
        size_t n = strcspn(names, "|");
        if (len == n) {
            size_t i = 0;
            for (; i < n; ++i) {
                if (tolower((unsigned char)model[i]) == tolower((unsigned char)names[i])) continue;
                if (i && i+1 < n && isdigit((unsigned char)model[i-1]) && isdigit((unsigned char)model[i+1])
                    && ((names[i] == '.' && model[i] == '-') || (names[i] == '-' && model[i] == '.'))) continue;
                break;
            }
            if (i == n) return true;
        }
        names += n;
        if (*names) ++names;
    }
    return false;
}

bool chacha_estimate(const char *provider, const char *model, chacha_usage *u) {
    if (!u) return false;
    u->currency = NULL;
    u->cost = 0;
    if (!model || !(u->prompt_tokens || u->completion_tokens || u->cached_tokens || u->cache_write_tokens))
        return false;
    bool filter = false;
    size_t count = sizeof(rates)/sizeof(*rates);
    if (provider && *provider)
        for (size_t i=0; i<count; i++) if (!strcasecmp(provider, rates[i].provider)) filter = true;
    while (isspace((unsigned char)*model)) ++model;
    if (!strncasecmp(model,"models/",7)) model+=7;
    const char *slash = strrchr(model, '/');
    const char *last = slash ? slash+1 : model;
    size_t len=strlen(model);
    while (len && isspace((unsigned char)model[len-1])) --len;
    size_t suffix=0;
    const char *decorations[]={"[1m]","-low","-medium","-high"};
    for (size_t i=0;i<4;i++) {
        size_t n=strlen(decorations[i]);
        if (i && strncasecmp(last,"gemini-",7)) continue;
        if (len>(size_t)(last-model)+n && !strncasecmp(model+len-n,decorations[i],n)) suffix=n;
    }
    for (int pass=0; pass<4; ++pass) {
        if ((pass&1) && !slash) continue;
        if (pass>=2 && !suffix) break;
        const char *candidate=(pass&1) ? last : model;
        size_t size=len-(candidate-model)-(pass>=2 ? suffix : 0);
        for (size_t i=0; i<count; i++) {
            const rate *r = rates+i;
            if (filter && strcasecmp(provider, r->provider)) continue;
            if (!matches(r->models,candidate,size)) continue;
            if (r->limit && u->prompt_tokens > r->limit) continue;
            if ((u->cached_tokens && r->cached < 0) || (u->cache_write_tokens && r->write < 0)) return false;
            double base = (double)u->prompt_tokens - u->cached_tokens - u->cache_write_tokens;
            u->cost = ((base > 0 ? base : 0)*r->input + u->completion_tokens*r->output +
                       u->cached_tokens*r->cached + u->cache_write_tokens*r->write) / 1e6;
            u->currency = r->currency;
            return true;
        }
    }
    return false;
}

void cc_merge_usage(chacha_usage *a, const chacha_usage *b) {
    if (!b->present) return;
    if (!a->present) { *a = *b; return; }
    if (a->currency && b->currency && !strcmp(a->currency, b->currency)) a->cost += b->cost;
    else if (!(a->prompt_tokens || a->completion_tokens || a->cached_tokens || a->cache_write_tokens)) {
        a->currency = b->currency;
        a->cost = b->cost;
    } else if (b->prompt_tokens || b->completion_tokens || b->cached_tokens || b->cache_write_tokens) {
        a->currency = NULL;
        a->cost = 0;
    }
    a->prompt_tokens += b->prompt_tokens;
    a->completion_tokens += b->completion_tokens;
    a->total_tokens += b->total_tokens;
    a->cached_tokens += b->cached_tokens;
    a->cache_write_tokens += b->cache_write_tokens;
}
