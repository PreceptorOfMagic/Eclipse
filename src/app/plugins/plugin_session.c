#include "plugin_session.h"

#include <Limelight.h>
#include <SDL_endian.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "logging.h"
#include "plugin_host.h"
#include "plugin_input.h"

/* The SDK's own limits (runtime/src/plugins/native/protocol.rs, runtime/src/video). */
#define HANDOFF_LIMIT (1024 * 1024)
#define REPLY_LIMIT 65536
#define PCM_LIMIT (1024 * 1024)
#define PUMP_US 5000
#define EVENTS_PER_PUMP 256
/* Ordinary pictures; the same bound the request announces as viewer.max_video_bytes. An independent 4K picture at
 * the bitrates the TVs take stays far below it. */
#define PICTURE_LIMIT (8 * 1024 * 1024)

typedef struct {
    plugin_json_t text;
    size_t limit;
} reply_t;

typedef struct {
    const plugin_sink_t *sink;
    plugin_stream_t stream;
    unsigned accepted;
    uint32_t sequence;
    bool refused_picture;
    int16_t *aligned;       /* PCM whose bytes are not aligned for int16_t */
    size_t aligned_bytes;
} run_t;

uint64_t plugin_session_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
}

static int32_t write_reply(void *destination, const uint8_t *bytes, size_t count) {
    reply_t *reply = destination;
    if (count == 0) {
        return 0;
    }
    if (bytes == NULL || count > reply->limit - reply->text.length || reply->text.failed) {
        reply->text.failed = true;
        return -1;
    }
    /* Opaque bytes: the handoff may hold anything, zeros included. */
    char *grown = realloc(reply->text.data, reply->text.length + count + 1);
    if (grown == NULL) {
        reply->text.failed = true;
        return -1;
    }
    memcpy(grown + reply->text.length, bytes, count);
    reply->text.data = grown;
    reply->text.length += count;
    grown[reply->text.length] = '\0';
    return 0;
}

/* ---- the negotiation reply ---- */

static const struct {
    const char *name;
    int format;
    bool ten_bit;
} PROFILES[] = {
        {"h264",       VIDEO_FORMAT_H264,             false},
        {"h264-444",   VIDEO_FORMAT_H264_HIGH8_444,   false},
        {"hevc",       VIDEO_FORMAT_H265,             false},
        {"hevc10",     VIDEO_FORMAT_H265_MAIN10,      true},
        {"hevc-444",   VIDEO_FORMAT_H265_REXT8_444,   false},
        {"hevc10-444", VIDEO_FORMAT_H265_REXT10_444,  true},
        {"av1",        VIDEO_FORMAT_AV1_MAIN8,        false},
        {"av110",      VIDEO_FORMAT_AV1_MAIN10,       true},
        {"av1-444",    VIDEO_FORMAT_AV1_HIGH8_444,    false},
        {"av110-444",  VIDEO_FORMAT_AV1_HIGH10_444,   true},
};

static bool read_profile(plugin_stream_t *out) {
    char name[sizeof(out->profile)];
    memcpy(name, out->profile, sizeof(name));
    char *suffix = strstr(name, "-hdr");
    out->hdr = suffix != NULL && strcmp(suffix, "-hdr") == 0;
    if (out->hdr) {
        *suffix = '\0';
    }
    for (size_t i = 0; i < sizeof(PROFILES) / sizeof(PROFILES[0]); ++i) {
        if (strcmp(name, PROFILES[i].name) == 0) {
            out->format = PROFILES[i].format;
            return !out->hdr || PROFILES[i].ten_bit;
        }
    }
    return false;
}

static bool read_int(plugin_json_value_t object, const char *key, int min, int max, int *out) {
    int64_t value;
    if (!plugin_json_int(plugin_json_get(object, key), min, max, &value)) {
        return false;
    }
    *out = (int) value;
    return true;
}

bool plugin_session_read_reply(const char *reply, size_t length, plugin_stream_t *out) {
    memset(out, 0, sizeof(*out));
    const plugin_json_value_t root = {reply, length};
    if (!plugin_json_valid(reply, length) || !plugin_json_is_object(root)) {
        return false;
    }
    out->contacts = plugin_json_bool(plugin_json_get(root, "contacts"), false);
    /* "audio" is ours: the players of the TVs want the sound's format before the first picture. */
    const plugin_json_value_t audio = plugin_json_get(root, "audio");
    if (plugin_json_is_object(audio) && (!read_int(audio, "rate", 8000, 384000, &out->audio_rate) ||
                                         !read_int(audio, "channels", 1, 8, &out->audio_channels))) {
        return false;
    }
    const plugin_json_value_t video = plugin_json_get(root, "video");
    if (!plugin_json_is_object(video)) {
        /* The key is required, and null means there is no picture. */
        return video.length == 4 && memcmp(video.text, "null", 4) == 0;
    }
    out->video = true;
    return read_int(video, "width", 256, 8192, &out->width) && read_int(video, "height", 256, 8192, &out->height) &&
           read_int(video, "fps", 10, 9999, &out->fps) &&
           plugin_json_copy(plugin_json_get(video, "profile"), out->profile, sizeof(out->profile)) &&
           read_profile(out);
}

/* ---- stream-io/1, called by the provider from start, pump, event and stop ---- */

static int32_t io_stopped(void *context) {
    const run_t *run = context;
    return run->sink->stopped(run->sink->context) ? 1 : 0;
}

static int32_t deliver(run_t *run, const plugin_picture_t *picture) {
    if (!run->stream.video || picture->data == NULL || picture->length == 0 || picture->length > PICTURE_LIMIT ||
        run->sink->stopped(run->sink->context)) {
        return -1;
    }
    const int rc = run->sink->picture(run->sink->context, picture);
    if (rc == 0) {
        plugin_input_presented(++run->accepted);
    } else if (rc < 0 && !run->refused_picture) {
        run->refused_picture = true;
        commons_log_error("Plugins", "The decoder cannot go on (picture %u, %u accepted)", picture->sequence,
                          run->accepted);
    }
    return rc;
}

static int32_t io_video(void *context, const uint8_t *data, size_t length, uint32_t sequence, uint64_t source_us,
                        uint32_t independent) {
    if (independent > 1) {
        return -1;
    }
    const uint64_t now = plugin_session_now_us();
    const plugin_picture_t picture = {data, length, sequence, source_us, now, now, independent != 0};
    return deliver(context, &picture);
}

static int32_t io_video_frame(void *context, const VsFrameV1 *frame) {
    const run_t *run = context;
    if (frame == NULL || frame->version != 1 || frame->size < sizeof(VsFrameV1)) {
        return -1;
    }
    const uint64_t now = plugin_session_now_us();
    /* A packet map only belongs to PyroWave, which no profile above names. */
    if (frame->count != 0 || frame->receive_us > frame->reassembled_us || frame->reassembled_us > now ||
        ((frame->flags & VS_HDR_ACTIVE) != 0 && !run->stream.hdr)) {
        return -1;
    }
    const plugin_picture_t picture = {frame->data, frame->bytes, frame->sequence, frame->source_us, frame->receive_us,
                                      frame->reassembled_us, (frame->flags & VS_INDEPENDENT) != 0};
    return deliver(context, &picture);
}

static int32_t submit_sound(run_t *run, const M7DataViewV1 *view) {
    if (view->channels == 0 || view->channels > 8 || view->rate < 8000 || view->rate > 384000 ||
        strcmp(view->encoding, "pcm_s16le") != 0 || view->frame_bytes != 2u * view->channels || view->offset != 0 ||
        view->record_bytes != view->bytes || view->bytes > PCM_LIMIT) {
        return -1;
    }
    if (view->event != M7_DATA_CHUNK) {
        return 0;
    }
    if (view->bytes == 0 || view->bytes % view->frame_bytes != 0) {
        return -1;
    }
    const int16_t *samples = (const int16_t *) (const void *) view->data;
    if ((uintptr_t) view->data % _Alignof(int16_t) != 0 || SDL_BYTEORDER != SDL_LIL_ENDIAN) {
        if (run->aligned_bytes < view->bytes) {
            int16_t *grown = realloc(run->aligned, view->bytes);
            if (grown == NULL) {
                return -1;
            }
            run->aligned = grown;
            run->aligned_bytes = view->bytes;
        }
        memcpy(run->aligned, view->data, view->bytes);
        for (size_t i = 0; i < view->bytes / 2; ++i) {
            run->aligned[i] = (int16_t) SDL_SwapLE16((uint16_t) run->aligned[i]);
        }
        samples = run->aligned;
    }
    return run->sink->sound(run->sink->context, samples, (int) (view->bytes / view->frame_bytes),
                            (int) view->channels, (int) view->rate);
}

static int32_t submit_message(const run_t *run, const M7DataViewV1 *view) {
    if (strcmp(view->encoding, PLUGIN_EVENT_ENCODING) != 0 || view->descriptor_bytes > REPLY_LIMIT ||
        !plugin_json_valid((const char *) view->descriptor, view->descriptor_bytes)) {
        return -1;
    }
    const plugin_json_value_t message = {(const char *) view->descriptor, view->descriptor_bytes};
    return plugin_json_is_object(message) && run->sink->message(run->sink->context, message) ? 0 : -1;
}

static int32_t io_submit(void *context, const char *output, const M7DataViewV1 *view) {
    run_t *run = context;
    if (output == NULL || view == NULL || view->size < sizeof(M7DataViewV1) || view->encoding == NULL ||
        view->event > M7_DATA_END || (view->bytes != 0 && view->data == NULL) ||
        (view->descriptor_bytes != 0 && view->descriptor == NULL) || view->offset > view->record_bytes ||
        view->bytes > view->record_bytes - view->offset ||
        (view->event != M7_DATA_CHUNK && (view->bytes != 0 || view->record_bytes != 0)) || io_stopped(context)) {
        return -1;
    }
    if (strcmp(output, "audio-output") == 0) {
        return submit_sound(run, view);
    }
    if (strcmp(output, "data-output") == 0) {
        return submit_message(run, view);
    }
    return -1;
}

static int32_t io_feedback(void *context, const M7LocalFeedbackV1 *pulse) {
    const run_t *run = context;
    if (pulse == NULL || pulse->duration_ms < 1 || pulse->duration_ms > 250 || io_stopped(context)) {
        return -1;
    }
    run->sink->pulse(run->sink->context, pulse->low, pulse->high, pulse->duration_ms);
    return 0;
}

static void io_discontinuity(void *context) {
    (void) context;
    plugin_input_ops.request_idr();
}

static int32_t io_audio_clock(void *context, M7AudioClockV1 *clock) {
    const run_t *run = context;
    return clock != NULL && run->sink->sound_clock(run->sink->context, clock) ? 1 : 0;
}

/* ---- the session ---- */

/** The one provider of a single-choice contract, or NULL. Checks what the ABI lets a caller check. */
static const M7MediaV1 *provider(M7PluginSession *session, size_t size, void **context) {
    for (uint32_t i = 0; session != NULL && i < m7_plugins_count(session); ++i) {
        const M7MediaV1 *table = m7_plugins_get(session, i, context);
        if (table != NULL && table->size >= size) {
            return table;
        }
    }
    return NULL;
}

static bool authorize(const char *request, size_t length, reply_t *handoff, plugin_result_t *why) {
    M7PluginSession *session = plugin_host_open("host-provider/1");
    void *context = NULL;
    const M7HostProviderV1 *host = (const M7HostProviderV1 *) provider(session, sizeof(M7HostProviderV1), &context);
    bool ok = false;
    if (host == NULL || host->call == NULL) {
        *why = PLUGIN_NOT_AVAILABLE;
    } else {
        const int rc = host->call(context, "authorize", (const uint8_t *) request, length, write_reply, handoff);
        ok = rc == 0 && !handoff->text.failed;
        *why = PLUGIN_REFUSED;
        if (!ok) {
            commons_log_error("Plugins", "The host provider refused the session (%d)", rc);
        }
    }
    if (session != NULL) {
        m7_plugins_close(session);
    }
    return ok;
}

/** Hands queued reports over. False when the queue broke or the provider refused one. */
static bool send_events(const M7SessionProviderV1 *api, void *context, const M7StreamIoV1 *io) {
    for (int i = 0; i < EVENTS_PER_PUMP; ++i) {
        size_t length;
        char *event = plugin_input_take(&length);
        if (event == NULL) {
            break;
        }
        const int rc = api->event(context, io, (const uint8_t *) event, length);
        if (rc != 0) {
            commons_log_error("Plugins", "The session provider refused a report (%d): %.120s", rc, event);
        }
        free(event);
        if (rc != 0) {
            return false;
        }
    }
    if (plugin_input_failed()) {
        commons_log_error("Plugins", "Input reports were lost: the session provider does not take them fast enough");
        return false;
    }
    return true;
}

static plugin_result_t play(const M7SessionProviderV1 *api, void *context, run_t *run) {
    const M7StreamIoV1 io = {
            .version = 1,
            .size = sizeof(M7StreamIoV1),
            .context = run,
            .now_us = plugin_session_now_us,
            .stopped = io_stopped,
            .video = io_video,
            .submit = io_submit,
            .feedback = io_feedback,
            .discontinuity = io_discontinuity,
            .audio_clock = io_audio_clock,
            .video_frame = io_video_frame,
    };
    if (io_stopped(run)) {
        return PLUGIN_ENDED;
    }
    plugin_input_open(run->stream.contacts);
    const int started = api->start(context, &io);
    if (started != 0) {
        plugin_input_close();
        commons_log_error("Plugins", "The session provider did not start (%d)", started);
        return io_stopped(run) ? PLUGIN_ENDED : PLUGIN_NOT_STARTED;
    }
    stream_link_set(&plugin_input_ops);
    run->sink->connected(run->sink->context);
    plugin_result_t result = PLUGIN_ENDED;
    while (!io_stopped(run)) {
        if (!send_events(api, context, &io) || run->refused_picture) {
            result = PLUGIN_FAILED;
            break;
        }
        run->sink->tick(run->sink->context);
        const int rc = api->pump(context, &io, PUMP_US);
        if (rc == 1) {
            break;
        }
        if (rc != 0 && rc != 2) {
            commons_log_error("Plugins", "The session provider failed (%d)", rc);
            result = PLUGIN_FAILED;
            break;
        }
    }
    /* What was released on the way out still reaches the hosts, then the provider's own stop lets go of the rest. */
    plugin_input_close();
    if (result == PLUGIN_ENDED && send_events(api, context, &io) && run->sink->quitting(run->sink->context)) {
        /* Ours: the SDK's stop() cannot tell leaving a game running from closing it. */
        static const char quit[] = "{\"kind\":\"quit\"}";
        api->event(context, &io, (const uint8_t *) quit, sizeof(quit) - 1);
    }
    api->stop(context, &io);
    return result;
}

plugin_result_t plugin_session_run(const char *request, size_t length, const plugin_sink_t *sink) {
    plugin_result_t result;
    reply_t handoff = {.limit = HANDOFF_LIMIT}, reply = {.limit = REPLY_LIMIT};
    run_t run = {.sink = sink};
    M7PluginSession *session = NULL;
    void *context = NULL;
    if (!authorize(request, length, &handoff, &result)) {
        goto done;
    }
    session = plugin_host_open("session-provider/1");
    const M7SessionProviderV1 *api =
            (const M7SessionProviderV1 *) provider(session, sizeof(M7SessionProviderV1), &context);
    if (api == NULL || api->negotiate == NULL || api->start == NULL || api->pump == NULL || api->event == NULL ||
        api->stop == NULL) {
        commons_log_error("Plugins", "No usable session provider");
        result = PLUGIN_NOT_AVAILABLE;
        goto done;
    }
    const int rc = api->negotiate(context, (const uint8_t *) request, length, (const uint8_t *) handoff.text.data,
                                  handoff.text.length, write_reply, &reply);
    if (rc != 0 || reply.text.failed) {
        commons_log_error("Plugins", "The session provider could not agree on a stream (%d)", rc);
        const plugin_json_value_t why = {reply.text.data, reply.text.length};
        if (!reply.text.failed && why.length > 0 && plugin_json_valid(why.text, why.length) && plugin_json_is_object(why)) {
            sink->message(sink->context, why);
        }
        result = PLUGIN_REFUSED;
        goto done;
    }
    if (!plugin_session_read_reply(reply.text.data, reply.text.length, &run.stream)) {
        commons_log_error("Plugins", "The session provider's stream cannot be played here: %.200s",
                          reply.text.data != NULL ? reply.text.data : "(no reply)");
        result = PLUGIN_UNSUPPORTED;
        goto done;
    }
    commons_log_info("Plugins", "Plugin stream: %dx%d at %d fps, %s; sound %d Hz %d ch", run.stream.width,
                     run.stream.height, run.stream.fps, run.stream.video ? run.stream.profile : "no picture",
                     run.stream.audio_rate, run.stream.audio_channels);
    if (!sink->prepare(sink->context, &run.stream)) {
        result = PLUGIN_NOT_STARTED;
        goto done;
    }
    result = play(api, context, &run);
done:
    if (session != NULL) {
        m7_plugins_close(session);
    }
    /* Only now: until the provider is gone, a late call must not end up in moonlight-common-c without a connection. */
    plugin_input_close();
    commons_log_info("Plugins", "Plugin session over: %u pictures played", run.accepted);
    free(run.aligned);
    plugin_json_free(&handoff.text);
    plugin_json_free(&reply.text);
    return result;
}
