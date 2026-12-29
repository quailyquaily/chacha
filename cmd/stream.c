#include <chacha/chacha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int print_event(void *ctx, const chacha_event *event) {
    (void)ctx;
    if (event->text_len && fwrite(event->text, 1, event->text_len, stdout) != event->text_len) return 1;
    return fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc != 3 && !(argc == 4 && !strcmp(argv[3], "--no-stream"))) {
        fprintf(stderr, "usage: stream MODEL PROMPT [--no-stream]\n");
        return 2;
    }
    const char *provider = getenv("CHACHA_PROVIDER");
    bool azure = provider && !strcmp(provider,"azure");
    chacha_config config = {
        .base_url=getenv(azure ? "AZURE_OPENAI_ENDPOINT" : "OPENAI_BASE_URL"),
        .api_key=getenv(azure ? "AZURE_OPENAI_API_KEY" : "OPENAI_API_KEY"),
        .azure_deployment=azure ? argv[1] : NULL,
        .azure_api_version=azure ? getenv("AZURE_OPENAI_API_VERSION") : NULL
    };
    chacha_message msg = {.role="user", .content=argv[2]};
    chacha_request req = {.provider=provider, .model=argv[1], .messages=&msg, .message_count=1,
                          .on_stream=argc == 3 ? print_event : NULL};
    chacha_error err;
    chacha_client *client = chacha_client_new(&config, &err);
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
