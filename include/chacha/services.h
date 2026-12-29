#pragma once
#include "chacha.h"

typedef enum {
    CHACHA_EVALUATE, CHACHA_EMBEDDING, CHACHA_RERANK, CHACHA_CLASSIFY,
    CHACHA_IMAGE, CHACHA_EDIT_IMAGE, CHACHA_AUDIO, CHACHA_AUDIO_TASK, CHACHA_SPEECH
} chacha_operation;

typedef struct {
    const char *filename, *mime_type;
    const void *data;
    size_t size; // Exact bytes, also required for a reader.
    size_t (*read)(void *context, void *dst, size_t capacity);
    void *context;
} chacha_file;

typedef struct {
    chacha_operation operation;
    const char *model, *input_json; // Object with operation fields. Provider comes from the client.
    const chacha_file *files;
    size_t file_count;
    const int *cancel_fd;
    chacha_emulation emulation; // Evaluate only.
    int poll_ms; // AudioTask, zero selects the default.
    int (*on_audio)(void *context,const void *data,size_t len);
    void *context;
} chacha_job;

typedef struct {
    unsigned char *data;
    size_t size;
    char *mime_type, *url;
} chacha_asset;

typedef struct {
    char *json, *raw, *text, *model;
    chacha_asset *assets;
    size_t asset_count;
    float *vectors; // Row major, embedding_count x dimensions.
    size_t embedding_count, dimensions;
    chacha_usage usage;
    double seconds;
    uint64_t characters;
    bool emulated;
    char task_id[40];
    int task_status;
} chacha_output;

// Always call chacha_output_free after a call, including errors. A failed
// judgment can still report usage. Streaming callbacks borrow bytes until return.
bool chacha_run(const chacha_client *client,const chacha_job *job,chacha_output *out,chacha_error *error);
void chacha_output_free(chacha_output *out);
