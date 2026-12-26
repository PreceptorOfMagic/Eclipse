/*
 * A STREAM THAT A PLUGIN PROVIDES (src/app/plugins). The session provider owns the connection to the hosts and hands
 * over one finished stream; this file plays it with what the app already has: the decoder path of
 * video/session_video.c, SS4S for sound, the controllers' rumble and lights. Used for co-op, where the provider is
 * the co-op plugin and the stream is the two PCs' composed picture.
 */
#include "session_worker_plugin.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_launch.h"
#include "app_session.h"
#include "backend/pcmanager.h"
#include "backend/pcmanager/worker/worker.h"
#include "errors.h"
#include "input/input_gamepad.h"
#include "logging.h"
#include "plugins/plugin_hevc.h"
#include "plugins/plugin_input.h"
#include "plugins/plugin_session.h"
#include "session_priv.h"
#include "stream/connection/session_connection.h"
#include "stream/stream_link.h"
#include "stream/video/coop_session.h"
#include "stream/video/session_video.h"
#include "ui/streaming/streaming.controller.h"
#include "util/bus.h"
#include "util/i18n.h"
#include "util/path.h"
#include "util/user_event.h"
#include "wired_nic.h"
#if TARGET_ANDROID
#include "platform/android/android_platform.h"
#endif

#define MAX_PADS 16

typedef struct {
    session_t *session;
    bool is_hevc, video_open, opened, sound_open, sound_failed;
    int sound_rate, sound_channels;
    uint64_t first_source_us;
    /* From the provider's "stats", for the statistics overlay: pictures its network lost so far, and the host's
     * capture and encode time of one picture in 1/10 ms. */
    int lost_pictures;
    int shown_pictures;
    plugin_hevc_t hevc;
    uint16_t host_latency;
    /* A pulse is over at this time; its controller, or -1. */
    uint64_t pulse_end_us;
    int pulse_pad;
    /* The provider's own reason for ending, shown instead of a general one. */
    char reason[256];
} player_t;

/* ---- the request ---- */

static void text(plugin_json_t *json, const char *value) {
    plugin_json_string(json, value, value != NULL ? strlen(value) : 0);
}

static void write_pads(plugin_json_t *json, bool first) {
    plugin_json_raw(json, "[");
    bool any = false;
    for (int pad = 0; pad < MAX_PADS; ++pad) {
        const int route = pad < APP_GAMEPAD_SLOTS ? app_configuration->coop_pad_pane[pad] : COOP_PAD_PRIMARY;
        if (route == COOP_PAD_BOTH || (route == COOP_PAD_SECONDARY) != first) {
            plugin_json_raw(json, "%s%d", any ? "," : "", pad);
            any = true;
        }
    }
    plugin_json_raw(json, "]");
}

static void write_host(plugin_json_t *json, const SERVER_DATA *server, int app_id, const char *app_name, bool first) {
    plugin_json_raw(json, "{\"address\":");
    text(json, server->serverInfo.address);
    plugin_json_raw(json, ",\"http_port\":%u,\"https_port\":%u,\"uuid\":", server->extPort, server->httpsPort);
    text(json, server->uuid);
    plugin_json_raw(json, ",\"name\":");
    text(json, server->hostname);
    plugin_json_raw(json, ",\"app_id\":%d,\"app_name\":", app_id);
    text(json, app_name);
    plugin_json_raw(json, ",\"pads\":");
    write_pads(json, first);
    char programs[STREAM_VOLUME_LIST_MAX];
    int pc;
    if (session_stream_volume(server, &pc, programs, sizeof(programs))) {
        plugin_json_raw(json, ",\"volume\":{\"pc\":%d,\"programs\":", pc);
        text(json, programs);
        plugin_json_raw(json, "}");
    }
    plugin_json_raw(json, "}");
}

/** The PCs of the session, player 1's first. False when one of them is not known (any more). */
static bool coop_servers(const session_t *session, const coop_session_t *coop, const SERVER_DATA *servers[2]) {
    uuidstr_t id;
    servers[0] = session->server;
    servers[1] = NULL;
    if (coop == NULL || !coop->valid) {
        return false;
    }
    uuidstr_fromstr(&id, coop->secondary_uuid);
    const pclist_t *node = pcmanager_node(pcmanager, &id);
    servers[1] = node != NULL ? node->server : NULL;
    return servers[1] != NULL;
}

static bool write_request(const session_t *session, plugin_json_t *json) {
    const STREAM_CONFIGURATION *stream = &session->config.stream;
    const coop_session_t *coop = coop_session_get();
    const SERVER_DATA *servers[2];
    if (!coop_servers(session, coop, servers)) {
        return false;
    }
    const bool vertical = coop->orientation == COOP_ORIENTATION_VERTICAL;
    const int channels = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(stream->audioConfiguration);
    plugin_json_raw(json, "{\"viewer\":{\"max_video_bytes\":%d,\"max_pixels\":%d,\"frame_version\":1},\"address\":",
                    8 * 1024 * 1024, 8192 * 4320);
    text(json, servers[0]->serverInfo.address);
    plugin_json_raw(json, ",\"app\":\"%d\",\"host\":null,\"resume\":null,\"mode\":{\"width\":%d,\"height\":%d,"
                          "\"fps\":%d},\"bitrate_kbps\":%d,\"profile\":", session->app_id, stream->width,
                    stream->height, stream->fps, stream->bitrate);
    text(json, (stream->supportedVideoFormats & VIDEO_FORMAT_H265_MAIN10) != 0 ? "hevc10-hdr" : "hevc");
    plugin_json_raw(json, ",\"audio\":true,\"channels\":%d,\"channel_mask\":%d,\"host_speakers\":%s,\"invocation\":{"
                          "\"eclipse\":\"" APP_VERSION "\",\"kind\":\"coop\",\"orientation\":\"%s\",\"hdr\":%s,"
                          "\"refresh_x100\":%d,\"key_dir\":", channels,
                    CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(stream->audioConfiguration),
                    session->config.local_audio ? "true" : "false", vertical ? "vertical" : "horizontal",
                    coop->hdr_allowed != 2 && app_configuration->hdr ? "true" : "false",
                    stream->clientRefreshRateX100);
    text(json, app_configuration->key_dir);
    /* The app's own executable: a provider that runs its second connection in a separate process starts this one, as
     * the app does without plugins (video/coop_coord.c). On Android that is the only file an app may execute. */
    char *self = path_self_executable_alloc();
    plugin_json_raw(json, ",\"peer\":");
    text(json, self);
    free(self);
    const int side = coop->orientation == COOP_ORIENTATION_VERTICAL ? COOP_ORIENTATION_VERTICAL
                                                                    : COOP_ORIENTATION_HORIZONTAL;
    plugin_json_raw(json, ",\"host_bitrate_kbps\":%d,\"stream_mode\":%d,\"gpu_hevc\":%s,\"host_tuning\":%s,"
                          "\"hosts\":[", app_configuration->coop_bitrate[side], coop->stream_mode,
                    coop->gpu_hevc ? "true" : "false", app_configuration->coop_host_tuning ? "true" : "false");
    write_host(json, servers[0], session->app_id, session->app_name, true);
    plugin_json_raw(json, ",");
    write_host(json, servers[1], coop->secondary_app_id,
               coop->secondary_app[0] != '\0' ? coop->secondary_app : COOP_SESSION_APP_NAME, false);
    plugin_json_raw(json, "]}}");
    return !json->failed;
}

/* ---- the sink: called on this thread, from inside the provider ---- */

static bool stopped(void *context) {
    session_t *session = ((player_t *) context)->session;
    SDL_LockMutex(session->mutex);
    const bool value = session->interrupted;
    SDL_UnlockMutex(session->mutex);
    return value;
}

static bool quitting(void *context) {
    return ((player_t *) context)->session->quitapp;
}

static bool open_sound(player_t *player, int rate, int channels) {
    if (player->sound_open) {
        SS4S_PlayerAudioClose(player->session->player);
        player->sound_open = false;
    }
    player->sound_rate = rate;
    player->sound_channels = channels;
    const SS4S_AudioInfo info = {
            .codec = SS4S_AUDIO_PCM_S16LE,
            .numOfChannels = channels,
            .sampleRate = rate,
            .samplesPerFrame = rate / 200,
            .appName = "Eclipse",
            .streamName = "Streaming",
    };
    const SS4S_AudioOpenResult result = SS4S_PlayerAudioOpen(player->session->player, &info);
    player->sound_open = result == SS4S_AUDIO_OPEN_OK;
    player->sound_failed = !player->sound_open;
    if (player->sound_failed) {
        /* As in audio/session_audio.c: a device without a usable output still shows the picture. */
        commons_log_warn("Session", "No usable audio output (open result %d): streaming without sound", (int) result);
    }
    audio_stream_info.format = "PCM";
    audio_stream_info.channels = channels == 2 ? "Stereo" : channels == 6 ? "5.1ch" : channels == 8 ? "7.1ch" : "Unknown";
    return player->sound_open;
}

static bool prepare(void *context, const plugin_stream_t *stream) {
    player_t *player = context;
    session_t *session = player->session;
    SS4S_PlayerSetWaitAudioVideoReady(session->player, stream->video && stream->audio_rate > 0);
    if (stream->video) {
        session->config.stream.width = stream->width;
        session->config.stream.height = stream->height;
        session->config.stream.fps = stream->fps;
        const int rc = ss4s_dec_callbacks.setup(stream->format, stream->width, stream->height, stream->fps, session, 0);
        if (rc != 0) {
            streaming_error(session, GS_WRONG_STATE, rc == CALLBACKS_SESSION_ERROR_VDEC_UNSUPPORTED
                                                     ? "Unsupported video codec." : "Failed to open video decoder.");
            return false;
        }
        player->video_open = true;
        player->is_hevc = (stream->format & VIDEO_FORMAT_MASK_H265) != 0;
        /* Read from the first picture's parameter sets in an ordinary stream; here the provider has said it. */
        vdec_stream_info.width = stream->width;
        vdec_stream_info.height = stream->height;
        streaming_set_hdr(session, stream->hdr);
    }
    if (stream->audio_rate > 0) {
        open_sound(player, stream->audio_rate, stream->audio_channels);
    }
    return true;
}

static void open_stream(player_t *player) {
    if (!player->opened) {
        player->opened = true;
        session_set_state(player->session, STREAMING_STREAMING);
        bus_pushevent(USER_STREAM_OPEN, NULL, NULL);
    }
}

static void connected(void *context) {
    player_t *player = context;
    /* With a picture, the loading dialog waits for the first one: a co-op provider composes only when both PCs are
     * there (streaming.controller.c, USER_STREAM_OPEN). */
    if (!player->video_open) {
        open_stream(player);
    }
}

static int picture(void *context, const plugin_picture_t *picture) {
    player_t *player = context;
    if (player->first_source_us == 0) {
        player->first_source_us = picture->source_us;
    }
    /* The decoder path keeps moonlight-common-c's millisecond clock, whose epoch is its own. */
    const uint64_t now_us = plugin_session_now_us(), now_ms = LiGetMillis();
    LENTRY entry = {.next = NULL, .data = (char *) picture->data, .length = (int) picture->length,
                    .bufferType = BUFFER_TYPE_PICDATA};
    DECODE_UNIT unit;
    memset(&unit, 0, sizeof(unit));
    vdec_unit_hidden = player->is_hevc && !plugin_hevc_shown(&player->hevc, picture->data, picture->length);
    player->shown_pictures += !vdec_unit_hidden;
    unit.frameNumber = player->shown_pictures + 1 + player->lost_pictures;   /* a gap is counted as lost */
    unit.frameHostProcessingLatency = player->host_latency;
    unit.frameType = picture->independent ? FRAME_TYPE_IDR : FRAME_TYPE_PFRAME;
    unit.receiveTimeMs = now_ms - (now_us - picture->receive_us) / 1000;
    unit.enqueueTimeMs = now_ms - (now_us - picture->reassembled_us) / 1000;
    unit.presentationTimeMs = picture->source_us > player->first_source_us
                              ? (unsigned) ((picture->source_us - player->first_source_us) / 1000) : 0;
    unit.fullLength = (int) picture->length;
    unit.bufferList = &entry;
    if (ss4s_dec_callbacks.submitDecodeUnit(&unit) == DR_NEED_IDR) {
        return 1;
    }
    open_stream(player);
    return 0;
}

static int sound(void *context, const int16_t *samples, int frames, int channels, int rate) {
    player_t *player = context;
    if (rate != player->sound_rate || channels != player->sound_channels) {
        open_sound(player, rate, channels);
    }
    if (!player->sound_open) {
        return 1;
    }
    /* SS4S takes at most what a device buffer holds; a provider may send up to a megabyte at once. */
    const int step = rate / 100;
    int rc = 0;
    for (int done = 0; done < frames; done += step) {
        const int part = frames - done < step ? frames - done : step;
        if (SS4S_PlayerAudioFeed(player->session->player, (const unsigned char *) (samples + done * channels),
                                 (size_t) part * channels * sizeof(int16_t)) != SS4S_AUDIO_FEED_OK) {
            rc = 1;
        }
    }
    return rc;
}

static bool sound_clock(void *context, M7AudioClockV1 *out) {
    const player_t *player = context;
    SS4S_AudioClock clock;
    if (!player->sound_open || !SS4S_AudioHasClock() || !SS4S_PlayerAudioGetClock(player->session->player, &clock) ||
        clock.observed_us == 0) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->position = clock.consumed_frames;
    out->time_us = clock.observed_us;
    out->rate = clock.sample_rate;
    return true;
}

static void pulse(void *context, uint16_t low, uint16_t high, uint16_t duration_ms) {
    player_t *player = context;
    app_input_t *input = &player->session->app->input;
    const int pad = plugin_input_last_pad();
    if (player->pulse_pad >= 0 && player->pulse_pad != pad) {
        app_input_gamepad_rumble(input, (unsigned short) player->pulse_pad, 0, 0);
    }
    app_input_gamepad_rumble(input, (unsigned short) pad, low, high);
    player->pulse_pad = pad;
    player->pulse_end_us = plugin_session_now_us() + duration_ms * 1000u;
}

static void tick(void *context) {
    player_t *player = context;
    if (player->pulse_pad >= 0 && plugin_session_now_us() >= player->pulse_end_us) {
        app_input_gamepad_rumble(&player->session->app->input, (unsigned short) player->pulse_pad, 0, 0);
        player->pulse_pad = -1;
    }
}

static bool member(plugin_json_value_t object, const char *key, int max, int *out) {
    int64_t value;
    if (!plugin_json_int(plugin_json_get(object, key), 0, max, &value)) {
        return false;
    }
    *out = (int) value;
    return true;
}

static bool hdr_message(session_t *session, plugin_json_value_t message) {
    const plugin_json_value_t data = plugin_json_get(message, "metadata");
    if (plugin_json_is_object(data)) {
        static const char *const names[] = {"red_x", "red_y", "green_x", "green_y", "blue_x", "blue_y", "white_x",
                                            "white_y", "max_luminance", "min_luminance", "max_cll", "max_fall"};
        int v[12];
        for (int i = 0; i < 12; ++i) {
            if (!member(data, names[i], UINT16_MAX, &v[i])) {
                return false;
            }
        }
        SS_HDR_METADATA metadata;
        memset(&metadata, 0, sizeof(metadata));
        for (int i = 0; i < 3; ++i) {
            metadata.displayPrimaries[i].x = (uint16_t) v[i * 2];
            metadata.displayPrimaries[i].y = (uint16_t) v[i * 2 + 1];
        }
        metadata.whitePoint.x = (uint16_t) v[6];
        metadata.whitePoint.y = (uint16_t) v[7];
        metadata.maxDisplayLuminance = (uint16_t) v[8];
        metadata.minDisplayLuminance = (uint16_t) v[9];
        metadata.maxContentLightLevel = (uint16_t) v[10];
        metadata.maxFrameAverageLightLevel = (uint16_t) v[11];
        plugin_input_set_hdr_metadata(&metadata);
    }
    streaming_set_hdr(session, plugin_json_bool(plugin_json_get(message, "enabled"), false));
    return true;
}

static bool message(void *context, plugin_json_value_t message) {
    player_t *player = context;
    session_t *session = player->session;
    app_input_t *input = &session->app->input;
    char kind[24];
    int pad, a, b, c;
    if (!plugin_json_copy(plugin_json_get(message, "kind"), kind, sizeof(kind))) {
        return false;
    }
    if (strcmp(kind, "hdr") == 0) {
        return player->video_open && hdr_message(session, message);
    }
    if (strcmp(kind, "notice") == 0) {
        char notice[256] = "";
        plugin_json_copy(plugin_json_get(message, "text"), notice, sizeof(notice));
        streaming_notice_show(notice[0] != '\0' ? notice : NULL);
        return true;
    }
    if (strcmp(kind, "error") == 0) {
        return plugin_json_copy(plugin_json_get(message, "text"), player->reason, sizeof(player->reason));
    }
    if (strcmp(kind, "stats") == 0) {
        if (member(message, "rtt_ms", INT32_MAX, &a) && member(message, "rtt_variance_ms", INT32_MAX, &b)) {
            plugin_input_set_rtt((uint32_t) a, (uint32_t) b);
        }
        if (member(message, "dropped", 100000, &a)) {
            player->lost_pictures += a;
        }
        if (member(message, "host_10us", INT32_MAX, &a) && member(message, "submitted", INT32_MAX, &b) && b > 0) {
            player->host_latency = (uint16_t) SDL_min(a / b, UINT16_MAX);
        }
        return true;
    }
    if (!member(message, "pad", MAX_PADS - 1, &pad)) {
        return false;
    }
    if (strcmp(kind, "rumble") == 0 && member(message, "low", UINT16_MAX, &a) &&
        member(message, "high", UINT16_MAX, &b)) {
        if (player->pulse_pad == pad) {
            player->pulse_pad = -1;     /* the host's own effect replaces the pulse, and its end */
        }
        app_input_gamepad_rumble(input, (unsigned short) pad, (unsigned short) a, (unsigned short) b);
        return true;
    }
    if (strcmp(kind, "trigger_rumble") == 0 && member(message, "left", UINT16_MAX, &a) &&
        member(message, "right", UINT16_MAX, &b)) {
        app_input_gamepad_rumble_triggers(input, (unsigned short) pad, (unsigned short) a, (unsigned short) b);
        return true;
    }
    if (strcmp(kind, "motion") == 0 && member(message, "sensor", 2, &a) && member(message, "rate", 1000, &b)) {
        app_input_gamepad_set_motion_event_state(input, (unsigned short) pad, (uint8_t) a, (uint16_t) b);
        return true;
    }
    if (strcmp(kind, "led") == 0 && member(message, "r", 255, &a) && member(message, "g", 255, &b) &&
        member(message, "b", 255, &c)) {
        app_input_gamepad_set_controller_led(input, (unsigned short) pad, (uint8_t) a, (uint8_t) b, (uint8_t) c);
        return true;
    }
    return false;
}

/* ---- the thread ---- */

static const char *result_text(plugin_result_t result) {
    switch (result) {
        case PLUGIN_NOT_AVAILABLE:
            return "The co-op plugin could not be loaded.";
        case PLUGIN_REFUSED:
            return "The co-op plugin could not reach an agreement with the two PCs.";
        case PLUGIN_UNSUPPORTED:
            return "The co-op plugin's stream cannot be played on this device.";
        case PLUGIN_NOT_STARTED:
            return "The co-op plugin could not start the stream.";
        default:
            return "The co-op plugin stopped unexpectedly.";
    }
}

static void update_host(app_t *app, const SERVER_DATA *server) {
    worker_context_t context = {.app = app, .manager = pcmanager};
    uuidstr_fromstr(&context.uuid, server->uuid);
    pcmanager_update_by_host(&context, server->serverInfo.address, server->extPort, true);
}

int session_worker_plugin(session_t *session) {
    app_t *app = session->app;
    player_t player = {.session = session, .pulse_pad = -1};
    session_set_state(session, STREAMING_CONNECTING);
    bus_pushevent(USER_STREAM_CONNECTING, NULL, NULL);
    streaming_error(session, GS_OK, "");
    memset(&audio_stream_info, 0, sizeof(audio_stream_info));
#if TARGET_ANDROID
    const STREAM_CONFIGURATION *stream = &session->config.stream;
    android_display_request_refresh(stream->clientRefreshRateX100 > 0 ? stream->clientRefreshRateX100
                                                                      : stream->fps * 100);
#endif
    /* Nothing of this process's own connection may be used from here on: there is none. */
    plugin_input_open(false);
    plugin_input_close();
    stream_link_set(&plugin_input_ops);
    const Uint32 started_ms = SDL_GetTicks();
    session->player = SS4S_PlayerOpen();
    SS4S_PlayerSetViewportSize(session->player, app->ui.width, app->ui.height);
    SS4S_PlayerSetUserdata(session->player, app);

    plugin_json_t request = {0};
    plugin_result_t result = PLUGIN_REFUSED;
    if (write_request(session, &request)) {
        const plugin_sink_t sink = {
                .context = &player,
                .stopped = stopped,
                .tick = tick,
                .quitting = quitting,
                .prepare = prepare,
                .connected = connected,
                .picture = picture,
                .sound = sound,
                .sound_clock = sound_clock,
                .pulse = pulse,
                .message = message,
        };
        result = plugin_session_run(request.data, request.length, &sink);
    } else {
        snprintf(player.reason, sizeof(player.reason), "%s", "The second PC of this co-op session is not known.");
    }
    plugin_json_free(&request);

    if (player.pulse_pad >= 0) {
        app_input_gamepad_rumble(&app->input, (unsigned short) player.pulse_pad, 0, 0);
    }
    const bool ended = result == PLUGIN_ENDED;
    if (!ended) {
        /* prepare() may have said it already, more exactly. */
        if (player.reason[0] != '\0' || streaming_errno == GS_OK) {
            streaming_error(session, GS_WRONG_STATE, "%s",
                            player.reason[0] != '\0' ? player.reason : result_text(result));
        }
    }
    if (!session->interrupted) {
        session_interrupt(session, false, ended ? STREAMING_INTERRUPT_HOST : STREAMING_INTERRUPT_ERROR);
    }
    if (player.opened) {
        bus_pushevent(USER_STREAM_CLOSE, NULL, NULL);
    }
    session_set_state(session, ended ? STREAMING_DISCONNECTING : STREAMING_ERROR);
    if (player.video_open) {
        ss4s_dec_callbacks.cleanup();
        vdec_unit_hidden = false;
        commons_log_info("Session", "%d of the plugin's pictures were for showing", player.shown_pictures);
    }
    if (player.sound_open) {
        SS4S_PlayerAudioClose(session->player);
    }
    commons_log_info("Session", "Plugin session end after %.1f s: %s (%s)", (SDL_GetTicks() - started_ms) / 1000.0,
                     ended ? "closed normally" : result_text(result),
                     session_interrupt_reason_text(session->interrupt_reason));
    vdec_stats_log_totals();

    const SERVER_DATA *servers[2];
    GS_CLIENT client = app_gs_client_new(app);
    coop_servers(session, coop_session_get(), servers);
    for (int i = 0; i < 2; ++i) {
        if (servers[i] != NULL) {
            update_host(app, servers[i]);
            session_log_host(client, servers[i]);
        }
    }
    gs_destroy(client);
    if (ended) {
        session_set_state(session, STREAMING_NONE);
    }
    SS4S_PlayerClose(session->player);
    session->player = NULL;
    stream_link_set(NULL);
    bus_pushevent(USER_STREAM_FINISHED, NULL, NULL);
    app_bus_post(app, (bus_actionfunc) app_session_destroy, app);
    return 0;
}
