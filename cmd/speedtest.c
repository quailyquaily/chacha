#include "args.h"
#include "config.h"
#include "services.h"
#include <sys/resource.h>

static FILE *csv;
static bool tool;
static int attempts;

static int observe(void *ctx,const chacha_event *e) {
    long *first=ctx;
    if (!*first && (e->text_len || e->tool_delta || e->reasoning_delta)) *first=cc_now();
    return 0;
}

static int speed(const stream_case *t) {
    const char *key=getenv(t->key_ref);
    if (!key || !*key || strpbrk(t->name,"\",\r\n")) {
        fprintf(stderr,"invalid name or missing key for %s\n",t->name);
        return 1;
    }
    chacha_config cfg={.provider=t->provider,.api_key=key,.base_url=t->base,.model=t->model,
        .timeout_ms=t->timeout*1000,.cloudflare_account_id=t->account_ref ? getenv(t->account_ref):NULL};
    chacha_error err;
    chacha_client *cl=chacha_client_new(&cfg,&err);
    if (!cl) return 1;
    const char *echo=t->prompt;
    chacha_message msgs[]={{.role="system",.content=tool ? "Call echo once with the exact user text.":"Repeat the exact user text with no changes."},
        {.role="user",.content=echo}};
    chacha_tool fn={.name="echo",.description="Return text unchanged",
        .parameters_json="{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}"};
    long first;
    chacha_request q={.messages=msgs,.message_count=2,.on_stream=EQ(t->provider,"cloudflare") ? NULL:observe,
        .context=&first,.options={.temperature=&t->temperature,.max_tokens=&t->max_tokens,.reasoning_effort=t->effort}};
    if (tool) { q.tools=&fn; q.tool_count=1; q.tool_choice="auto"; }
    int n=attempts ?: t->attempts ?: 3;
    int passed=0;
    long total=0;
    for (int i=1;i<=n;i++) {
        struct rusage before,after;
        getrusage(RUSAGE_SELF,&before);
        long start=cc_now();
        first=0;
        chacha_result *r=chacha_chat(cl,&q,&err);
        long end=cc_now();
        getrusage(RUSAGE_SELF,&after);
        long cpu=(after.ru_utime.tv_sec-before.ru_utime.tv_sec+after.ru_stime.tv_sec-before.ru_stime.tv_sec)*1000000+
            after.ru_utime.tv_usec-before.ru_utime.tv_usec+after.ru_stime.tv_usec-before.ru_stime.tv_usec;
        bool ok=r && r->text && EQ(r->text,echo);
        if (tool) {
            ok=false;
            if (r && r->choice_count && r->choices[0].tool_call_count==1) {
                chacha_tool_call *call=r->choices[0].tool_calls;
                const char *args=call->arguments ?: "";
                yyjson_doc *doc=yyjson_read(args,strlen(args),0);
                ok=call->name && EQ(call->name,"echo") && EQ(STR(yyjson_doc_get_root(doc),"text"),echo);
                yyjson_doc_free(doc);
            }
        }
        if (ok) passed++;
        total+=end-start;
        fprintf(csv,"%s,%s,%d,%d,%ld,%ld,%ld,%ld,%llu,%llu,%.12g,%s,%d\n",t->name,tool ? "toolcalling":"echo",
            i,ok,first ? first-start:-1,end-start,cpu,after.ru_maxrss,
            (unsigned long long)(r ? r->usage.prompt_tokens:0),(unsigned long long)(r ? r->usage.completion_tokens:0),
            r ? r->usage.cost:0,r && r->usage.currency ? r->usage.currency:"",err.http_status);
        chacha_result_free(r);
    }
    fprintf(stderr,"%s passed=%d/%d mean_ms=%.2f\n",t->name,passed,n,(double)total/n);
    chacha_client_free(cl);
    return passed!=n;
}

int main(int argc,char **argv) {
    arguments a={argc,argv};
    if (flag(a,"help") || argc<2) {
        puts("speedtest --config FILE [--method echo|toolcalling] [--output CSV] [--attempts N] run [NAME]");
        return argc<2 ? 2:0;
    }
    const char *method=option(a,"method","echo"),*out=option(a,"output",option(a,"csv",NULL));
    tool=EQ(method,"toolcalling");
    attempts=number(a,"attempts",0);
    int i=argc-1;
    if (!EQ(argv[i],"run")) i--;
    if ((!tool && !EQ(method,"echo")) || !EQ(argv[i],"run") || attempts>10000) return 2;
    if (!valid_options(a,1,i,
        "method= output= csv= attempts= config=")) return 2;
    csv=out ? fopen(out,"wx"):stdout;
    if (!csv) return 2;
    fputs("name,method,attempt,ok,first_ms,total_ms,cpu_us,peak_rss_kib,input_tokens,output_tokens,cost,currency,http_status\n",csv);
    int rc=run_config(option(a,"config","../uniai/cmd/speedtest/config.example.yaml"),argv[i+1],
        (stream_case){.attempts=3,.temperature=1,.prompt="speedtest-echo-20260211",.timeout=90},speed);
    if (fclose(csv)) return 1;
    return rc;
}
