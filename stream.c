#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "yyjson.h"

// Fixture format: one data line per event, one choice, LF separators.
static size_t text_only(const char *input, size_t len, char *output) {
    const char *end = input + len;
    size_t used = 0;
    alignas(max_align_t) char pool[8192];
    while (input < end) {
        const char *nl = memchr(input, '\n', end - input);
        if (!nl) break;
        const char *line = input;
        input = nl + 1;
        if (nl - line < 6 || memcmp(line, "data: ", 6)) continue;
        const char *data = line + 6;
        size_t n = nl - data;
        if (n == 6 && !memcmp(data, "[DONE]", 6)) return used;

        yyjson_alc alc;
        if (!yyjson_alc_pool_init(&alc, pool, sizeof(pool))) return SIZE_MAX;
        yyjson_doc *doc = yyjson_read_opts((char *)data, n, 0, &alc, NULL);
        if (!doc) return SIZE_MAX;
        yyjson_val *choices = yyjson_obj_get(yyjson_doc_get_root(doc), "choices");
        yyjson_val *delta = yyjson_obj_get(yyjson_arr_get_first(choices), "delta");
        yyjson_val *content = yyjson_obj_get(delta, "content");
        if (yyjson_is_str(content)) {
            size_t size = yyjson_get_len(content);
            memcpy(output + used, yyjson_get_str(content), size);
            used += size;
        }
        yyjson_doc_free(doc);
    }
    return SIZE_MAX;
}

static size_t read_file(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) exit(1);
    size_t n = fread(buf, 1, cap, f);
    if (!n || n == cap || ferror(f)) exit(1);
    fclose(f);
    return n;
}

static double now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(1);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) return 1;
    int rounds = argc == 4 ? atoi(argv[3]) : 5;
    static char input[65536], expected[65536];
    size_t len = read_file(argv[1], input, sizeof(input));
    size_t want = read_file(argv[2], expected, sizeof(expected));
    for (int round = 0; round < rounds; round++) {
        double start = now(), elapsed;
        int count = 0;
        do {
            for (int i = 0; i < 100; i++) {
                char *out = malloc(len);
                if (!out || text_only(input, len, out) != want || memcmp(out, expected, want)) {
                    fprintf(stderr, "SSE decode or text comparison failed\n");
                    return 1;
                }
                free(out);
            }
            count += 100;
            elapsed = now() - start;
        } while (elapsed < 1.0);
        printf("%d bytes -> %d bytes  %d ops  %.0f ns/op  %.2f MB/s\n",
               (int)len, (int)want, count, elapsed * 1e9 / count, len * 1e-6 * count / elapsed);
    }
}
