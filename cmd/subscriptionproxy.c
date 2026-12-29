#include "args.h"
#include <chacha/subscription.h>
#include "services.h"

static int authorize(void *ctx,const char *url,const char *user,char *callback,size_t size) {
    (void)ctx;
    printf("Visit %s\n",url);
    if (user) printf("Device code %s\n",user);
    else puts("Paste the callback URL or code#state");
    fflush(stdout);
    return callback && !fgets(callback,size,stdin);
}

int serve(arguments args,chacha_subscription cfg);

int main(int argc,char **argv) {
    arguments args={argc,argv};
    if (argc<2 || flag(args,"help")) {
        puts("subscriptionproxy login|status|refresh|logout|serve --backend codex|grok|claude --token-file FILE\n"
             "serve [--listen 127.0.0.1:8080] [--model MODEL] [--codex-token-file FILE --grok-token-file FILE --claude-token-file FILE]");
        return argc<2 ? 2:0;
    }
    if (!valid_options(args,2,argc,
        "backend= token-file= issuer= api-base= client-id= scope= timeout-ms= model= "
        "codex-token-file= grok-token-file= claude-token-file= codex-client-id= grok-client-id= "
        "claude-client-id= claude-code-version= listen= refresh-interval=")) return 2;
    chacha_subscription cfg={.backend=option(args,"backend",NULL),.token_file=option(args,"token-file",NULL),
        .issuer=option(args,"issuer",NULL),.api_base=option(args,"api-base",NULL),
        .client_id=option(args,"client-id",NULL),.scope=option(args,"scope",NULL),.timeout_ms=number(args,"timeout-ms",0)};
    if (EQ(argv[1],"serve")) return serve(args,cfg);
    chacha_error err={0};
    bool ok;
    if (EQ(argv[1],"login")) ok=chacha_login(&cfg,authorize,NULL,&err);
    else if (EQ(argv[1],"logout")) ok=chacha_logout(&cfg,&err);
    else if (EQ(argv[1],"refresh")) ok=chacha_refresh(&cfg,true,&err);
    else if (EQ(argv[1],"status")) {
        chacha_token_status status;
        ok=chacha_status(&cfg,&status,&err);
        if (ok) printf("%s expires_at=%lld expired=%d refreshable=%d\n",cfg.backend,
            (long long)status.expires_at,status.expired,status.refreshable);
    } else return 2;
    if (!ok) fprintf(stderr,"%s (HTTP %d)\n",err.message,err.http_status);
    return !ok;
}
