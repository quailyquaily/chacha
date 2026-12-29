#include "internal.h"

static const char *env(const char *name,const char *fallback) {
    const char *s=getenv(name);
    return s && *s ? s:fallback;
}

chacha_client *chacha_client_from_env(const char *provider,chacha_error *err) {
    if (!provider || !*provider) provider=env("CHACHA_PROVIDER","openai");
    chacha_config cfg={.provider=provider};
    if (!strcmp(provider,"jina")) {
        cfg.api_key=getenv("JINA_API_KEY");
        cfg.base_url=env("JINA_API_BASE",NULL);
    } else if (!strcmp(provider,"typesafe")) {
        cfg.api_key=getenv("TYPESAFE_API_KEY");
        cfg.base_url=env("TYPESAFE_API_BASE",NULL);
        cfg.model=getenv("EVALUATE_MODEL");
    } else if (!strcmp(provider,"doubao_speech")) {
        cfg.api_key=getenv("DOUBAO_SPEECH_API_KEY");
        cfg.base_url=env("DOUBAO_SPEECH_API_BASE",NULL);
    } else if (!strcmp(provider,"azure")) {
        cfg.base_url=env("AZURE_OPENAI_ENDPOINT",NULL);
        cfg.api_key=getenv("AZURE_OPENAI_API_KEY");
        cfg.azure_deployment=env("AZURE_OPENAI_DEPLOYMENT",getenv("AZURE_OPENAI_MODEL"));
        cfg.azure_api_version=getenv("AZURE_OPENAI_API_VERSION");
    } else if (!strcmp(provider,"anthropic")) {
        cfg.base_url=env("ANTHROPIC_BASE_URL",getenv("ANTHROPIC_API_BASE"));
        cfg.api_key=getenv("ANTHROPIC_API_KEY");
        cfg.model=getenv("ANTHROPIC_MODEL");
    } else if (!strcmp(provider,"minimax")) {
        cfg.base_url=env("MINIMAX_BASE_URL",getenv("MINIMAX_API_BASE"));
        cfg.api_key=getenv("MINIMAX_API_KEY");
        cfg.model=getenv("MINIMAX_MODEL");
    } else if (!strcmp(provider,"gemini")) {
        cfg.base_url=env("GEMINI_BASE_URL",getenv("GEMINI_API_BASE"));
        cfg.api_key=env("GEMINI_API_KEY",getenv("OPENAI_API_KEY"));
        cfg.model=env("GEMINI_MODEL",getenv("OPENAI_MODEL"));
    } else if (!strcmp(provider,"cloudflare")) {
        cfg.base_url=env("CLOUDFLARE_BASE_URL",getenv("CLOUDFLARE_API_BASE"));
        cfg.api_key=getenv("CLOUDFLARE_API_TOKEN");
        cfg.cloudflare_account_id=getenv("CLOUDFLARE_ACCOUNT_ID");
        cfg.model=getenv("OPENAI_MODEL");
    } else if (!strcmp(provider,"bedrock")) {
        cfg.base_url=env("AWS_ENDPOINT_URL_BEDROCK_RUNTIME",NULL);
        cfg.aws_region=env("AWS_REGION",getenv("AWS_DEFAULT_REGION"));
        cfg.aws_access_key_id=getenv("AWS_ACCESS_KEY_ID");
        cfg.aws_secret_access_key=getenv("AWS_SECRET_ACCESS_KEY");
        cfg.aws_session_token=getenv("AWS_SESSION_TOKEN");
        cfg.model=getenv("AWS_BEDROCK_MODEL_ARN");
    } else {
        cfg.base_url=env("OPENAI_BASE_URL",getenv("OPENAI_API_BASE"));
        cfg.api_key=getenv("OPENAI_API_KEY");
        cfg.model=getenv("OPENAI_MODEL");
    }
    return chacha_client_new(&cfg,err);
}
