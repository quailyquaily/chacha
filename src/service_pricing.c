#include "services.h"

static const struct rate {
    const char *kind,*provider,*model,*currency;
    double text,media,cached_text,cached_media,text_out,media_out,second,characters;
} rates[]={
#include "service_rates.inc"
};

static uint64_t modality(J *list,const char *name) {
    J *v;
    size_t i,n;
    uint64_t total=0;
    EACH(list) if (EQ(STR(v,"modality"),name)) total+=NUM(v,"tokenCount");
    return total;
}

void svc_usage(service *s,J *u) {
    if (!yyjson_is_obj(u)) return;
    chacha_usage *a=&s->out->usage;
    a->present=true;
    a->prompt_tokens=NUM(u,"input_tokens") ?: NUM(u,"prompt_tokens") ?: NUM(u,"total_input_tokens") ?: NUM(u,"promptTokenCount");
    a->completion_tokens=NUM(u,"output_tokens") ?: NUM(u,"total_output_tokens") ?: NUM(u,"candidatesTokenCount");
    a->total_tokens=NUM(u,"total_tokens") ?: NUM(u,"totalTokenCount") ?: a->prompt_tokens+a->completion_tokens;
    J *in=GET(u,"input_tokens_details") ?: GET(u,"input_token_details");
    J *out=GET(u,"output_token_details"),*cache=GET(in,"cached_tokens_details");
    s->media_in=NUM(in,"audio_tokens")+NUM(in,"image_tokens")+modality(GET(u,"promptTokensDetails"),"IMAGE");
    s->text_in=NUM(in,"text_tokens") ?: modality(GET(u,"promptTokensDetails"),"TEXT");
    if (s->job->operation<CHACHA_AUDIO && a->prompt_tokens>s->text_in+s->media_in) s->text_in=a->prompt_tokens-s->media_in;
    s->cached_text=NUM(in,"cached_text_tokens")+NUM(cache,"text_tokens")+modality(GET(u,"cacheTokensDetails"),"TEXT");
    s->cached_media=NUM(in,"cached_image_tokens")+NUM(cache,"audio_tokens")+modality(GET(u,"cacheTokensDetails"),"IMAGE");
    a->cached_tokens=NUM(in,"cached_tokens") ?: s->cached_media+s->cached_text;
    if (s->job->operation==CHACHA_IMAGE || s->job->operation==CHACHA_EDIT_IMAGE) {
        s->text_out=modality(GET(u,"candidatesTokensDetails"),"TEXT");
        s->media_out=modality(GET(u,"candidatesTokensDetails"),"IMAGE");
        if (!s->media_out && a->completion_tokens>=s->text_out) s->media_out=a->completion_tokens-s->text_out;
        s->text_out+=NUM(u,"thoughtsTokenCount");
        a->completion_tokens+=NUM(u,"thoughtsTokenCount");
        if (!GET(u,"totalTokenCount") && !GET(u,"total_tokens")) a->total_tokens=a->prompt_tokens+a->completion_tokens;
    } else {
        s->media_out=NUM(out,"audio_tokens");
        s->text_out=NUM(out,"text_tokens");
    }
}

void svc_price(service *s) {
    chacha_output *o=s->out;
    chacha_usage *u=&o->usage;
    chacha_operation op=s->job->operation;
    const char *provider=EQ(s->provider,"minimax") && (EQ(s->route.host,"api.minimaxi.com") || EQ(s->route.host,"api.minimax.cn")) ? "minimax_cn":s->provider;
    const char *kind=op==CHACHA_EVALUATE ? "evaluate":op>=CHACHA_AUDIO ? "audio":
        op>=CHACHA_IMAGE ? "image":"";
    if (op==CHACHA_EVALUATE && s->root) {
        J *usage=GET(s->root,"usage");
        bool gem=EQ(provider,"gemini");
        if (!yyjson_is_uint(GET(usage,gem ? "total_input_tokens":"input_tokens")) ||
            !yyjson_is_uint(GET(usage,gem ? "total_output_tokens":"output_tokens"))) return;
    }
    if (o->seconds>0 || o->characters) u->present=true;
    if (!u->present || s->cached_media>s->media_in || s->cached_text>s->text_in) return;
    for (size_t i=0;i<sizeof(rates)/sizeof(*rates);i++) {
        const struct rate *r=&rates[i];
        if (!EQ(kind,r->kind) || !EQ(provider,r->provider) || !EQ(o->model ?: s->model,r->model)) continue;
        if ((r->second && o->seconds<=0) || (r->characters && !o->characters) ||
            (!r->second && !r->characters && !u->total_tokens && op>=CHACHA_AUDIO)) return;
        if ((s->cached_text && !r->cached_text) || (s->cached_media && !r->cached_media) ||
            u->cached_tokens>s->cached_text+s->cached_media) return;
        if (u->prompt_tokens>s->media_in+s->text_in) {
            if (r->text!=r->media) return;
            s->text_in=u->prompt_tokens-s->media_in;
        }
        if (u->completion_tokens>s->media_out+s->text_out) {
            if (r->media_out && r->text_out!=r->media_out) return;
            s->text_out=u->completion_tokens-s->media_out;
        }
        u->cost=r->second*o->seconds+((s->text_in-s->cached_text)*r->text+
            (s->media_in-s->cached_media)*r->media+s->cached_text*r->cached_text+
            s->cached_media*r->cached_media+s->text_out*r->text_out+s->media_out*r->media_out+
            o->characters*r->characters)/1000000;
        if (u->cost>=0 && u->cost<1000000) u->cost=(uint64_t)(u->cost*1e12+.5)/1e12;
        u->currency=r->currency;
        return;
    }
}
