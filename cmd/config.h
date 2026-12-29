#pragma once
#include <chacha/chacha.h>

typedef struct {
    const char *name, *provider, *base, *key_ref, *model, *prompt, *effort, *account_ref;
    const char *json_mode, *cache_breakpoint, *inference_provider;
    const char *base_ref, *key_options, *label;
    int attempts;
    double temperature;
    int max_tokens, timeout, budget;
    bool has_budget;
} stream_case;

int run_config(const char *path,const char *name,stream_case defaults,int (*run)(const stream_case *));
int model_config(const char *path,int (*run)(const stream_case *models,size_t n));
