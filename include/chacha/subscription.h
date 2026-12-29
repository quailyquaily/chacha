#pragma once
#include "chacha.h"

typedef struct {
    const char *backend; // codex, grok (xai), claude
    const char *token_file; // Caller-owned private file. Use a separate path per backend.
    const char *client_id, *scope, *claude_version;
    const char *issuer, *api_base, *ca_file; // Optional trusted HTTPS overrides.
    int timeout_ms;
    const int *cancel_fd;
} chacha_subscription;

typedef struct {
    int64_t expires_at;
    bool refreshable, expired;
} chacha_token_status;

// For Claude, fill callback with code#state or the complete redirect URL.
// For device login callback is NULL. Return nonzero to cancel login.
typedef int (*chacha_authorize)(void *context,const char *url,const char *user_code,
                                char *callback,size_t capacity);
bool chacha_login(const chacha_subscription *,chacha_authorize,void *,chacha_error *);
bool chacha_status(const chacha_subscription *,chacha_token_status *,chacha_error *);
bool chacha_refresh(const chacha_subscription *,bool force,chacha_error *);
bool chacha_logout(const chacha_subscription *,chacha_error *);
// On HTTP 401 re-read credentials, refresh if still rejected, and retry once.
chacha_result *chacha_subscription_chat(const chacha_subscription *,const chacha_request *,chacha_error *);
