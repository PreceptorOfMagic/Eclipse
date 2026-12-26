/* Joins two HEVC files with coop_join.h, one picture of each at a time.
 *   coop_join_cli rows|columns FIRST SECOND OUT MAP [LATE_FIRST LATE_SECOND]
 * LATE_n: every n-th time that stream's picture is not there yet. MAP gets, per joined picture, the picture of each
 * stream it must show. */
#include "stream/video/coop_join.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PICTURES_MAX 4096
#define OUT_MAX (32u << 20)

typedef struct {
    unsigned char *data;
    size_t len, start[PICTURES_MAX + 1];
    unsigned count, next;
} stream_t;

static void load(stream_t *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL || fseek(f, 0, SEEK_END) != 0) {
        perror(path);
        exit(2);
    }
    s->len = (size_t) ftell(f);
    rewind(f);
    s->data = malloc(s->len);
    if (s->data == NULL || fread(s->data, 1, s->len, f) != s->len) {
        perror(path);
        exit(2);
    }
    fclose(f);
    /* A picture starts at the parameter sets before it, or else at its first slice. */
    bool slices = false;
    for (size_t i = 0; i + 5 < s->len; ++i) {
        const unsigned char *p = s->data + i;
        if (p[0] != 0 || p[1] != 0 || p[2] != 1) {
            continue;
        }
        const int type = p[3] >> 1 & 0x3F;
        const bool starts = type >= 32 ? type < 40 : (p[5] & 0x80) != 0;
        if (starts && slices && s->count + 1 < PICTURES_MAX) {
            s->start[++s->count] = i;
            slices = false;
        }
        slices |= type < 32;
        i += 3;
    }
    s->start[++s->count] = s->len;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fputs("coop_join_cli rows|columns FIRST SECOND OUT MAP [LATE_FIRST LATE_SECOND]\n", stderr);
        return 2;
    }
    static stream_t stream[2];
    load(&stream[0], argv[2]);
    load(&stream[1], argv[3]);
    FILE *out = fopen(argv[4], "wb"), *map = fopen(argv[5], "w");
    unsigned char *joined = malloc(OUT_MAX);
    coop_join_t *join = coop_join_create(strcmp(argv[1], "columns") == 0);
    if (out == NULL || map == NULL || joined == NULL || join == NULL) {
        return 2;
    }
    int status = 0;
    for (unsigned tick = 0; status == 0 && stream[0].next < stream[0].count && stream[1].next < stream[1].count; ++tick) {
        bool any = false;
        for (int i = 0; i < 2; ++i) {
            stream_t *s = &stream[i];
            const unsigned late = argc > 6 + i ? (unsigned) atoi(argv[6 + i]) : 0;
            if (late > 0 && tick % late == late - 1) {
                continue;
            }
            const coop_join_result_t result = coop_join_put(join, i, s->data + s->start[s->next],
                                                            s->start[s->next + 1] - s->start[s->next]);
            if (result != COOP_JOIN_OK) {
                printf("stream %d picture %u refused (%d): %s\n", i, s->next, result, coop_join_reason(join));
                status = 3;
            }
            s->next++;
            any = true;
        }
        size_t size[3];
        if (status != 0 || !any) {
            continue;
        }
        const size_t n = coop_join_emit(join, true, joined, OUT_MAX, size);
        if (n == 0 || n != size[0] + size[1] + size[2] || fwrite(joined, 1, n, out) != n) {
            puts("nothing written");
            status = 1;
        }
        fprintf(map, "%u %u\n", stream[0].next - 1, stream[1].next - 1);
    }
    coop_join_destroy(join);
    free(joined);
    free(stream[0].data);
    free(stream[1].data);
    fclose(out);
    fclose(map);
    return status;
}
