/*
 * A viewer without a screen: runs the co-op provider through the SDK's plugin manager, as an application would, and
 * keeps what it hands over. For testing against real hosts (README.md).
 *
 *   eclipse-coop-probe PLUGINS PRIVATE REQUEST.json SECONDS OUT.h265 [OUT.pcm] [EVENTS]
 *
 * EVENTS is a text file of "<milliseconds> <event JSON>" lines, in order. The second PC's process is started from
 * this executable with --coop-secondary, as in the application: ECLIPSE_APP names the application to run instead.
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "plugin_manager.h"
#include "stream_provider.h"

typedef struct {
    FILE *video, *audio;
    uint64_t start_us, first_us, last_us, longest_gap_us;
    unsigned pictures, independent, audio_blocks, reports;
    size_t audio_bytes, largest;
} viewer_t;

typedef struct {
    char bytes[65536];
    size_t len;
} text_t;

static volatile int32_t stopping;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
}

static int32_t stopped(void *context) {
    (void) context;
    return stopping;
}

static int32_t video(void *context, const uint8_t *data, size_t bytes, uint32_t sequence, uint64_t source_us,
                     uint32_t independent) {
    (void) sequence;
    (void) source_us;
    viewer_t *viewer = context;
    const uint64_t now = now_us();
    if (viewer->pictures == 0) {
        if (!independent) {
            return 1;
        }
        viewer->first_us = now;
    } else if (now - viewer->last_us > viewer->longest_gap_us) {
        viewer->longest_gap_us = now - viewer->last_us;
    }
    viewer->last_us = now;
    ++viewer->pictures;
    viewer->independent += independent != 0;
    viewer->largest = bytes > viewer->largest ? bytes : viewer->largest;
    return fwrite(data, 1, bytes, viewer->video) == bytes ? 0 : -1;
}

static int32_t submit(void *context, const char *output, const M7DataViewV1 *view) {
    viewer_t *viewer = context;
    if (strcmp(output, "audio-output") == 0) {
        ++viewer->audio_blocks;
        viewer->audio_bytes += view->bytes;
        if (viewer->audio != NULL) {
            fwrite(view->data, 1, view->bytes, viewer->audio);
        }
        return 0;
    }
    ++viewer->reports;
    printf("report %6" PRIu64 " ms %.*s\n", (now_us() - viewer->start_us) / 1000, (int) view->descriptor_bytes,
           (const char *) view->descriptor);
    return 0;
}

static int32_t feedback(void *context, const M7LocalFeedbackV1 *pulse) {
    (void) context;
    (void) pulse;
    return 0;
}

static void discontinuity(void *context) {
    (void) context;
    puts("discontinuity");
}

static int32_t audio_clock(void *context, M7AudioClockV1 *clock) {
    (void) context;
    (void) clock;
    return 0;
}

static int32_t append(void *destination, const uint8_t *bytes, size_t count) {
    text_t *text = destination;
    if (count >= sizeof(text->bytes) - text->len) {
        return -1;
    }
    memcpy(text->bytes + text->len, bytes, count);
    text->len += count;
    text->bytes[text->len] = '\0';
    return 0;
}

static bool read_text(const char *path, text_t *text) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    text->len = fread(text->bytes, 1, sizeof(text->bytes) - 1, file);
    text->bytes[text->len] = '\0';
    fclose(file);
    return true;
}

static int fail(const char *what) {
    const char *why = m7_plugins_error();
    fprintf(stderr, "%s: %s\n", what, why != NULL ? why : "no reason given");
    return 1;
}

int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; ++i) {
        const char *app = getenv("ECLIPSE_APP");
        if (strcmp(argv[i], "--coop-secondary") == 0 && app != NULL) {
            argv[0] = (char *) app;
            execv(app, argv);
            perror(app);
            return 127;
        }
    }
    if (argc < 6) {
        fprintf(stderr, "usage: %s PLUGINS PRIVATE REQUEST.json SECONDS OUT.h265 [OUT.pcm] [EVENTS]\n", argv[0]);
        return 2;
    }
    static text_t request, handoff, media, events;
    if (!read_text(argv[3], &request) || (argc > 7 && !read_text(argv[7], &events))) {
        perror("input");
        return 1;
    }
    viewer_t viewer = {.video = fopen(argv[5], "wb"), .audio = argc > 6 ? fopen(argv[6], "wb") : NULL};
    if (viewer.video == NULL) {
        perror(argv[5]);
        return 1;
    }
    M7PluginManager *manager = m7_plugins_create("eclipse-coop-probe", "1.0.0", argv[2], argv[1]);
    if (manager == NULL) {
        return fail("manager");
    }
    char *checked = m7_plugins_check_media(manager);
    if (checked == NULL) {
        return fail("check");
    }
    printf("providers %s\n", checked);
    m7_plugins_free(checked);

    const M7OpenV1 open = {.size = sizeof(open)};
    M7PluginSession *hosts = m7_plugins_open(manager, "host-provider/1", &open);
    M7PluginSession *sessions = hosts != NULL ? m7_plugins_open(manager, "session-provider/1", &open) : NULL;
    if (sessions == NULL) {
        return fail("open");
    }
    void *host_context = NULL, *context = NULL;
    const M7HostProviderV1 *host = (const M7HostProviderV1 *) m7_plugins_get(hosts, 0, &host_context);
    const M7SessionProviderV1 *session = (const M7SessionProviderV1 *) m7_plugins_get(sessions, 0, &context);
    if (host == NULL || session == NULL) {
        return fail("provider");
    }

    const M7StreamIoV1 io = {
            .version = 1,
            .size = sizeof(io),
            .context = &viewer,
            .now_us = now_us,
            .stopped = stopped,
            .video = video,
            .submit = submit,
            .feedback = feedback,
            .discontinuity = discontinuity,
            .audio_clock = audio_clock,
    };
    viewer.start_us = now_us();
    int result = 1;
    if (host->call(host_context, "authorize", (const uint8_t *) request.bytes, request.len, append, &handoff) != 0) {
        puts("not authorized");
    } else if (session->negotiate(context, (const uint8_t *) request.bytes, request.len,
                                  (const uint8_t *) handoff.bytes, handoff.len, append, &media) != 0) {
        puts("not negotiated");
    } else if (printf("media %s\n", media.bytes), session->start(context, &io) != 0) {
        puts("not started");
    } else {
        const uint64_t began = now_us(), end = began + strtoull(argv[4], NULL, 10) * 1000000u;
        printf("started after %" PRIu64 " ms\n", (began - viewer.start_us) / 1000);
        char *next = events.bytes;
        int32_t pumped = 0;
        while (now_us() < end && (pumped == 0 || pumped == 2)) {
            char *json = next;
            const uint64_t due = strtoull(next, &json, 10);
            if (json != next && now_us() - began >= due * 1000u) {
                const size_t len = strcspn(json, "\n");
                if (session->event(context, &io, (const uint8_t *) json, len) != 0) {
                    printf("refused %.*s\n", (int) len, json);
                }
                next = json + len;
                continue;
            }
            pumped = session->pump(context, &io, 4000);
        }
        printf("pump ended with %d\n", pumped);
        session->stop(context, &io);
        result = pumped < 0;
    }
    m7_plugins_close(sessions);
    m7_plugins_close(hosts);
    m7_plugins_destroy(manager);
    const double seconds = (double) (viewer.last_us - viewer.first_us) / 1e6;
    printf("pictures %u (%u independent, %.1f/s, longest gap %" PRIu64 " ms, largest %zu bytes), sound %u blocks "
           "%zu bytes, reports %u\n", viewer.pictures, viewer.independent,
           seconds > 0 ? (viewer.pictures - 1) / seconds : 0.0, viewer.longest_gap_us / 1000, viewer.largest,
           viewer.audio_blocks, viewer.audio_bytes, viewer.reports);
    fclose(viewer.video);
    if (viewer.audio != NULL) {
        fclose(viewer.audio);
    }
    return result;
}
