/*
 * A complete host-provider/1 and session-provider/1 in one source, as a plugin author would write it: only the SDK's
 * public headers. SLOT picks the half. It "connects" to an Annex B file (ECLIPSE_TEST_STREAM, one access unit
 * delimiter per picture) and plays it in a loop with a tone, and writes down everything the app hands it
 * (ECLIPSE_TEST_LOG).
 */
#include "stream_provider.h"
#include "stream_compat.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FPS 60
#define RATE 48000
#define BLOCK 240

typedef struct {
    uint8_t *file;
    size_t size, at;
    uint32_t sequence;
    uint64_t started_us, sound_frames;
    int hevc, waiting, extras_sent, after_quit;
} link_t;

static void note(const char *fmt, ...) {
    const char *path = getenv("ECLIPSE_TEST_LOG");
    FILE *log = path != NULL ? fopen(path, "a") : NULL;
    if (log == NULL) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vfprintf(log, fmt, args);
    va_end(args);
    fputc('\n', log);
    fclose(log);
}

static void *open_provider(const M7OpenV1 *open) {
    (void) open;
    return calloc(1, sizeof(link_t));
}

static void close_provider(void *context) {
    link_t *link = context;
    note("close " SLOT);
    free(link->file);
    free(link);
}

static int32_t call(void *context, const char *operation, const uint8_t *args, size_t length, M7WriteV1 write,
                    void *destination) {
    (void) context;
    note("%s %.*s", operation, (int) length, (const char *) args);
    if (strcmp(operation, "authorize") != 0 || getenv("ECLIPSE_TEST_REFUSE") != NULL) {
        return -1;
    }
    /* Opaque to the app: a zero byte must survive. */
    return write(destination, (const uint8_t *) "pass\0word", 9);
}

static int32_t negotiate(void *context, const uint8_t *request, size_t request_bytes, const uint8_t *handoff,
                         size_t handoff_bytes, M7WriteV1 write, void *destination) {
    link_t *link = context;
    (void) request;
    if (request_bytes == 0 || handoff_bytes != 9 || memcmp(handoff, "pass\0word", 9) != 0) {
        return -1;
    }
    if (getenv("ECLIPSE_TEST_DISAGREE") != NULL) {
        static const char why[] = "{\"kind\":\"error\",\"text\":\"PC-B is asleep.\"}";
        write(destination, (const uint8_t *) why, sizeof(why) - 1);
        return -1;
    }
    const char *reply = getenv("ECLIPSE_TEST_REPLY");
    FILE *file = fopen(getenv("ECLIPSE_TEST_STREAM"), "rb");
    if (reply == NULL || file == NULL) {
        return -1;
    }
    fseek(file, 0, SEEK_END);
    link->size = (size_t) ftell(file);
    rewind(file);
    link->file = malloc(link->size);
    const size_t got = fread(link->file, 1, link->size, file);
    fclose(file);
    link->hevc = strstr(reply, "hevc") != NULL;
    return got == link->size ? write(destination, (const uint8_t *) reply, strlen(reply)) : -1;
}

static int32_t message(const M7StreamIoV1 *io, const char *json) {
    M7DataViewV1 view = {.size = sizeof(view), .encoding = "application/x-eclipse-event+json",
                         .descriptor = (const uint8_t *) json, .descriptor_bytes = strlen(json)};
    return io->submit(io->context, "data-output", &view);
}

static int32_t start(void *context, const M7StreamIoV1 *io) {
    link_t *link = context;
    if (io->version != 1 || io->size < sizeof(*io) || getenv("ECLIPSE_TEST_NO_START") != NULL) {
        return -1;
    }
    link->started_us = io->now_us();
    note("start");
    return 0;
}

/** The start of the access unit after @p from, at its delimiter. */
static size_t next_unit(const link_t *link, size_t from) {
    for (size_t i = from; i + 4 < link->size; ++i) {
        if (link->file[i] == 0 && link->file[i + 1] == 0 && link->file[i + 2] == 0 && link->file[i + 3] == 1 &&
            (link->hevc ? ((link->file[i + 4] >> 1) & 0x3F) == 35 : (link->file[i + 4] & 0x1F) == 9)) {
            return i;
        }
    }
    return link->size;
}

static int independent(const link_t *link, size_t at, size_t end) {
    for (size_t i = at; i + 3 < end; ++i) {
        if (link->file[i] == 0 && link->file[i + 1] == 0 && link->file[i + 2] == 1) {
            const int type = link->hevc ? (link->file[i + 3] >> 1) & 0x3F : link->file[i + 3] & 0x1F;
            if (link->hevc ? type >= 16 && type <= 21 : type == 5) {
                return 1;
            }
        }
    }
    return 0;
}

static int32_t send_sound(link_t *link, const M7StreamIoV1 *io) {
    int16_t samples[BLOCK * 2];
    for (int i = 0; i < BLOCK; ++i) {
        const int phase = (int) ((link->sound_frames + (uint64_t) i) * 440 * 4 / RATE % 4);
        samples[i * 2] = samples[i * 2 + 1] = phase < 2 ? 3000 : -3000;
    }
    link->sound_frames += BLOCK;
    M7DataViewV1 view = {.size = sizeof(view), .encoding = "pcm_s16le", .channels = 2, .rate = RATE, .frame_bytes = 4,
                         .data = (const uint8_t *) samples, .bytes = sizeof(samples), .record_bytes = sizeof(samples)};
    return io->submit(io->context, "audio-output", &view);
}

static void send_extras(const M7StreamIoV1 *io) {
    const M7LocalFeedbackV1 pulse = {1000, 2000, 50}, too_long = {1, 1, 251};
    note("messages %d %d %d %d", message(io, "{\"kind\":\"rumble\",\"pad\":1,\"low\":0,\"high\":65535}"),
         message(io, "{\"kind\":\"nonsense\",\"pad\":1}"), message(io, "{\"kind\":"),
         message(io, "{\"kind\":\"notice\",\"text\":\"A \\u201ctest\\u201d stream\"}"));
    note("pulses %d %d", io->feedback(io->context, &pulse), io->feedback(io->context, &too_long));
}

static int32_t pump(void *context, const M7StreamIoV1 *io, uint64_t wait_us) {
    link_t *link = context;
    const uint64_t now = io->now_us(), elapsed = now - link->started_us;
    if (getenv("ECLIPSE_TEST_END_AFTER") != NULL && link->sequence >= (uint32_t) atoi(getenv("ECLIPSE_TEST_END_AFTER"))) {
        return 1;
    }
    if (getenv("ECLIPSE_TEST_FAIL_AFTER") != NULL &&
        link->sequence >= (uint32_t) atoi(getenv("ECLIPSE_TEST_FAIL_AFTER"))) {
        message(io, "{\"kind\":\"error\",\"text\":\"The second PC went away.\"}");
        return -7;
    }
    if (link->sound_frames * 1000000 / RATE < elapsed) {
        return send_sound(link, io) < 0 ? -1 : 2;
    }
    if ((uint64_t) link->sequence * 1000000 / FPS > elapsed) {
        const struct timespec pause = {0, (long) (wait_us < 1000 ? wait_us : 1000) * 1000};
        nanosleep(&pause, NULL);
        return 0;
    }
    if (link->at >= link->size) {
        link->at = 0;
    }
    const size_t end = next_unit(link, link->at + 4);
    const int key = independent(link, link->at, end);
    int rc = 0;
    if (key || !link->waiting) {
        const uint64_t source = (uint64_t) link->sequence * 1000000 / FPS + 1;
        if (link->sequence % 2 == 0) {
            rc = io->video(io->context, link->file + link->at, end - link->at, link->sequence + 1, source,
                           (uint32_t) key);
        } else {
            const VsFrameV1 frame = {.version = 1, .size = sizeof(frame), .sequence = link->sequence + 1,
                                     .flags = key ? VS_INDEPENDENT : 0, .source_us = source, .receive_us = now,
                                     .reassembled_us = now, .data = link->file + link->at, .bytes = end - link->at};
            rc = io->video_frame(io->context, &frame);
        }
        if (rc == 1) {
            note("refused %u", link->sequence + 1);
        }
        link->waiting = rc == 1;
    }
    link->sequence++;
    link->at = end;
    if (!link->extras_sent && link->sequence > 5) {
        link->extras_sent = 1;
        send_extras(io);
    }
    return rc < 0 ? -1 : 2;
}

static int32_t event(void *context, const M7StreamIoV1 *io, const uint8_t *json, size_t bytes) {
    link_t *link = context;
    (void) io;
    if (strstr((const char *) json, "\"presented\"") == NULL) {
        note("event %.*s", (int) bytes, (const char *) json);
    }
    if (strstr((const char *) json, "\"refresh\"") != NULL) {
        link->waiting = 1;
    }
    return 0;
}

static void stop(void *context, const M7StreamIoV1 *io) {
    link_t *link = context;
    M7AudioClockV1 clock;
    const int clocked = io->audio_clock(io->context, &clock);
    note("stop after %u pictures, clock %d", link->sequence, clocked);
}

M7_MEDIA_EXPORT const M7MediaV1 *m7_get_media_v1(void) {
    static M7HostProviderV1 host;
    static M7SessionProviderV1 session;
    M7MediaV1 base = {.version = M7_MEDIA_ABI, .id = "core." SLOT ".eclipse-test", .contract = SLOT "/1",
                      .open = open_provider, .close = close_provider};
    if (strcmp(SLOT, "host-provider") == 0) {
        base.size = sizeof(host);
        host = (M7HostProviderV1) {base, call};
        return &host.base;
    }
    base.size = sizeof(session);
    session = (M7SessionProviderV1) {base, negotiate, start, pump, event, stop};
    return &session.base;
}
