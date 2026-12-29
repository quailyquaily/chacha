#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int print_event(void *ctx, const chacha_event *event) {
    (void)ctx;
    if (event->text_len && fwrite(event->text, 1, event->text_len, stdout) != event->text_len) return 1;
    return fflush(stdout);
}

static int execute(chacha_client *client,chacha_request req,chacha_error err) {
    chacha_result *result = client ? chacha_chat(client, &req, &err) : NULL;
    chacha_client_free(client);
    if (!result) {
        if (err.code == CHACHA_HTTP) fprintf(stderr, "HTTP %d\n", err.http_status);
        else if (err.code == CHACHA_PROTOCOL) fprintf(stderr, "invalid or incomplete response\n");
        else fprintf(stderr, "error %d: %s\n", err.code, err.message);
        return 1;
    }
    if (!req.on_stream) fwrite(result->text, 1, result->text_len, stdout);
    putchar('\n');
    fprintf(stderr, "finish=%s", result->finish_reason ? result->finish_reason : "unknown");
    if (result->usage.present) fprintf(stderr, " tokens=%llu", (unsigned long long)result->usage.total_tokens);
    fputc('\n', stderr);
    chacha_result_free(result);
    return 0;
}

static int run_case(const stream_case *t) {
    const char *key=getenv(t->key_ref);
    if (!key || !*key) {
        fprintf(stderr,"missing API key for %s\n",t->name);
        return 1;
    }
    chacha_config cfg={.provider=t->provider,.base_url=t->base,.api_key=key,.model=t->model,.timeout_ms=t->timeout*1000};
    chacha_message msg={.role="user",.content=t->prompt};
    chacha_request q={.messages=&msg,.message_count=1,.on_stream=print_event,
        .options={.max_tokens=&t->max_tokens,.reasoning_details=true,.reasoning_effort=t->effort,
                  .reasoning_budget=t->has_budget ? &t->budget:NULL}};
    chacha_error err;
    chacha_client *cl=chacha_client_new(&cfg,&err);
    printf("%s (%s / %s)\n",t->name,t->provider,t->model);
    return execute(cl,q,err);
}

int main(int argc, char **argv) {
    if ((argc==4 || argc==5) && !strcmp(argv[1],"--config") && !strcmp(argv[3],"run"))
        return run_config(argv[2],argc==5 ? argv[4]:NULL,(stream_case){0},run_case);
    if (argc != 3 && !(argc == 4 && !strcmp(argv[3], "--no-stream"))) {
        fprintf(stderr, "usage: stream MODEL PROMPT [--no-stream] | stream --config FILE run [NAME]\n");
        return 2;
    }
    const char *provider = getenv("CHACHA_PROVIDER");
    bool azure = provider && !strcmp(provider,"azure");
    chacha_config config = {
        .base_url=getenv("AZURE_OPENAI_ENDPOINT"), .api_key=getenv("AZURE_OPENAI_API_KEY"),
        .provider="azure", .azure_deployment=argv[1], .azure_api_version=getenv("AZURE_OPENAI_API_VERSION")
    };
    chacha_message msg = {.role="user", .content=argv[2]};
    chacha_request req = {.provider=provider, .model=argv[1], .messages=&msg, .message_count=1,
                          .on_stream=argc == 3 ? print_event : NULL};
    chacha_error err;
    chacha_client *client = azure ? chacha_client_new(&config,&err) : chacha_client_from_env(provider,&err);
    return execute(client,req,err);
}
