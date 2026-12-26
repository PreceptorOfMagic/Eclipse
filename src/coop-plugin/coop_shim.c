#include "coop_shim.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "app_launch.h"
#include "backend/pcmanager.h"
#include "backend/pcmanager/priv.h"
#include "logging.h"
#include "plugins/plugin_host.h"
#include "stream/session.h"
#include "stream/session_worker_plugin.h"
#include "stream/video/session_video.h"
#include "ui/streaming/streaming.controller.h"
#include "util/bus.h"
#include "util/diag_logs.h"
#include "util/diag_report.h"

/* Pictures the session thread has not collected yet. It collects them within a few milliseconds, so this only fills
 * when the viewer is stuck, and then the prediction chain is given up rather than latency built. The exact join sends three for each shown one, and at its start the few pictures the second PC sent
 * while the first PC's keyframe was on its way, all at once: 12 overflowed there and the start repeated for ever. */
#define PICTURES 48
/* PCM blocks, normally 5 ms each. */
#define BLOCKS 64
#define REPORTS 64
#define REPORT_MAX 512
#define ACTIONS 32
/* session_video.c passes on at most one keyframe request a second and drops the rest, so one request is repeated past
 * that interval (IDR_REQUEST_MIN_INTERVAL_MS) unless a fresh picture arrives first. */
#define KEYFRAME_ASK_US 1200000u

typedef struct {
    unsigned char *data;
    size_t cap, len;
} picture_t;

typedef struct {
    bus_actionfunc run;
    void *data;
} action_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake;
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;

static app_t *shim_app;
static uint16_t shim_pad_mask;
static picture_t pictures[PICTURES], blocks[BLOCKS];
static size_t picture_head, picture_count, block_head, block_count;
static char reports[REPORTS][REPORT_MAX];
static size_t report_head, report_count;
static action_t actions[ACTIONS];
static size_t action_count;
static bool chain_broken;
static uint64_t ask_until_us;   /* 0 = no keyframe wanted */
static uint32_t sequence;
static bool joined;             /* pictures reach the viewer: both PCs are in them */
static int pcm_rate, pcm_channels;

/* SS4S_Player is opaque to every caller; its address is all that is used. */
static char player_token;

/* ---- application state the streaming code reads ---- */

app_t *global = NULL;
PCONFIGURATION app_configuration = NULL;
pcmanager_t *pcmanager = NULL;

static bool coop_requested;

bool app_launch_coop_requested(void) { return coop_requested; }

void app_launch_set_coop_requested(bool requested) { coop_requested = requested; }

/* One stream beside this device's own display is a different feature, and has no place in a two-host provider. */
bool app_launch_local_pane(void) { return false; }

bool app_launch_local_pane_vertical(void) { return false; }

bool app_launch_local_pane_first(void) { return false; }

/* A plugin session of the application, started from inside this one: there is none. */
bool app_launch_plugin_coop(void) { return false; }

void app_launch_set_plugin_coop(bool active) { (void) active; }

bool plugin_host_has_session_provider(void) { return false; }

int session_worker_plugin(session_t *session) {
    (void) session;
    return -1;
}

/* Co-op never asks a host to switch its monitor off (coop.dialog.c, start_stream). */
#define HOST_MONITOR_OFF_ENV "ECLIPSE_HOST_MONITOR_OFF"

void app_launch_keep_host_monitors_on(void) { setenv(HOST_MONITOR_OFF_ENV, "0", 1); }

bool app_launch_host_monitor_off(void) { return false; }

GS_CLIENT app_gs_client_new(app_t *app) { return gs_new(app->settings.key_dir); }

/* The application redirects stderr into the log it keeps; its answer comes with the invocation. */
static bool logs_kept;

void coop_shim_keep_logs(bool kept) { logs_kept = kept; }

bool diag_logs_active(void) { return logs_kept; }

/* The host list is the application's, and so is the line about each computer in it. */
void diag_report_log_host(const struct pclist_t *node) { (void) node; }

/* ---- queues ---- */

static void wake_init(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&wake, &attr);
    pthread_condattr_destroy(&attr);
}

static bool store(picture_t *slot, const void *data, size_t len) {
    if (len > slot->cap) {
        unsigned char *grown = realloc(slot->data, len);
        if (grown == NULL) {
            return false;
        }
        slot->data = grown;
        slot->cap = len;
    }
    memcpy(slot->data, data, len);
    slot->len = len;
    return true;
}

void coop_shim_reset(app_t *app, uint16_t pad_mask) {
    pthread_once(&wake_once, wake_init);
    pthread_mutex_lock(&lock);
    shim_app = app;
    shim_pad_mask = pad_mask;
    picture_head = picture_count = block_head = block_count = 0;
    report_head = report_count = action_count = 0;
    chain_broken = false;
    ask_until_us = 0;
    sequence = 0;
    joined = false;
    pcm_rate = pcm_channels = 0;
    pthread_mutex_unlock(&lock);
}

void coop_shim_release(void) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < PICTURES; ++i) {
        free(pictures[i].data);
        pictures[i] = (picture_t) {0};
    }
    for (size_t i = 0; i < BLOCKS; ++i) {
        free(blocks[i].data);
        blocks[i] = (picture_t) {0};
    }
    picture_count = block_count = report_count = action_count = 0;
    shim_app = NULL;
    pthread_mutex_unlock(&lock);
}

void coop_shim_report(const char *fmt, ...) {
    char text[REPORT_MAX];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t) n >= sizeof(text)) {
        return;
    }
    pthread_once(&wake_once, wake_init);
    pthread_mutex_lock(&lock);
    if (report_count == REPORTS) {
        /* The newest state is the one that matters: a stale rumble must not outlive its stop. */
        report_head = (report_head + 1) % REPORTS;
        report_count--;
    }
    memcpy(reports[(report_head + report_count++) % REPORTS], text, (size_t) n + 1);
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
}

static uint64_t now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000u + (uint64_t) now.tv_nsec / 1000u;
}

/** @c lock must be held. */
static void want_keyframe(void) {
    ask_until_us = now_us() + KEYFRAME_ASK_US;
}

bool coop_shim_joined(void) {
    pthread_mutex_lock(&lock);
    const bool value = joined;
    pthread_mutex_unlock(&lock);
    return value;
}

void coop_shim_need_keyframe(void) {
    pthread_mutex_lock(&lock);
    want_keyframe();
    pthread_mutex_unlock(&lock);
}

/** HEVC: does this access unit start a new prediction chain (its first slice is an IRAP picture)? */
static bool starts_chain(const unsigned char *p, size_t len) {
    for (size_t i = 0; i + 4 < len; ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            const int type = (p[i + 3] >> 1) & 0x3F;
            if (type < 32) {
                return type >= 16 && type <= 23;
            }
            i += 3;
        }
    }
    return false;
}

static bool pending(void) {
    return picture_count > 0 || block_count > 0 || report_count > 0 || action_count > 0 || chain_broken;
}

bool coop_shim_drain(const M7StreamIoV1 *io, uint64_t wait_us) {
    pthread_mutex_lock(&lock);
    if (!pending() && wait_us > 0) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        const uint64_t ns = (uint64_t) until.tv_nsec + (wait_us % 1000000u) * 1000u;
        until.tv_sec += (time_t) (wait_us / 1000000u + ns / 1000000000u);
        until.tv_nsec = (long) (ns % 1000000000u);
        while (!pending() && pthread_cond_timedwait(&wake, &lock, &until) == 0) {
        }
    }
    action_t run[ACTIONS];
    const size_t runs = action_count;
    memcpy(run, actions, runs * sizeof(run[0]));
    action_count = 0;
    const bool broken = chain_broken;
    chain_broken = false;
    pthread_mutex_unlock(&lock);

    for (size_t i = 0; i < runs; ++i) {
        run[i].run(run[i].data);
    }
    if (broken) {
        io->discontinuity(io->context);
    }

    /* One slot is lent to the viewer at a time. The producer only writes slots outside head..head+count, and the lent
     * one stays counted until the call returns. */
    pthread_mutex_lock(&lock);
    for (int budget = PICTURES; budget > 0 && (picture_count > 0 || block_count > 0); --budget) {
        if (block_count > 0) {
            const picture_t *block = &blocks[block_head];
            const int rate = pcm_rate, channels = pcm_channels;
            pthread_mutex_unlock(&lock);
            const M7DataViewV1 view = {
                    .size = sizeof(view),
                    .encoding = "pcm_s16le",
                    .channels = (uint32_t) channels,
                    .rate = (uint32_t) rate,
                    .speaker_mask = channels == 2 ? 0x3 : 0,
                    .frame_bytes = (size_t) channels * sizeof(int16_t),
                    .data = block->data,
                    .bytes = block->len,
                    .record_bytes = block->len,
                    .event = M7_DATA_CHUNK,
            };
            io->submit(io->context, "audio-output", &view);
            pthread_mutex_lock(&lock);
            block_head = (block_head + 1) % BLOCKS;
            block_count--;
        }
        if (picture_count > 0) {
            const picture_t *picture = &pictures[picture_head];
            const uint32_t number = sequence++;
            pthread_mutex_unlock(&lock);
            const int32_t result = io->video(io->context, picture->data, picture->len, number, 0,
                                             starts_chain(picture->data, picture->len) ? 1 : 0);
            pthread_mutex_lock(&lock);
            picture_head = (picture_head + 1) % PICTURES;
            picture_count--;
            if (result == 1) {
                want_keyframe();
            }
        }
    }
    while (report_count > 0) {
        char text[REPORT_MAX];
        strcpy(text, reports[report_head]);
        report_head = (report_head + 1) % REPORTS;
        report_count--;
        pthread_mutex_unlock(&lock);
        const M7DataViewV1 view = {
                .size = sizeof(view),
                .encoding = "application/x-eclipse-event+json",
                .event = M7_DATA_CHUNK,
                .descriptor = (const uint8_t *) text,
                .descriptor_bytes = strlen(text),
        };
        /* A viewer without a data sink answers -1; the stream is whole without these. */
        io->submit(io->context, "data-output", &view);
        pthread_mutex_lock(&lock);
    }
    const bool more = pending();
    pthread_mutex_unlock(&lock);
    return more;
}

/* ---- the UI bus: actions run on the session thread, notifications have no listener here ---- */

bool bus_pushevent(int which, void *data1, void *data2) {
    (void) which;
    (void) data1;
    (void) data2;
    return true;
}

bool app_bus_post(app_t *app, bus_actionfunc action, void *data) {
    (void) app;
    pthread_mutex_lock(&lock);
    const bool room = action_count < ACTIONS;
    if (room) {
        actions[action_count++] = (action_t) {action, data};
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
    return room;
}

/* There is no UI thread to wait for, and waiting for the session thread would deadlock its own join. The list of PCs
 * insists on the thread that owns it, so for the length of the action that is this one. */
bool app_bus_post_sync(app_t *app, bus_actionfunc action, void *data) {
    (void) app;
    pcmanager_t *manager = pcmanager;
    const SDL_threadID owner = manager != NULL ? manager->thread_id : 0;
    if (manager != NULL) {
        manager->thread_id = SDL_ThreadID();
    }
    action(data);
    if (manager != NULL) {
        manager->thread_id = owner;
    }
    return true;
}

void app_bus_drain() {}

bool ui_should_block_input() { return false; }

/* The application's overlay sees one composed stream; these are the primary connection's own numbers, once a second. */
bool streaming_stats_shown() { return true; }

bool streaming_refresh_stats() {
    const VIDEO_STATS *s = &vdec_summary_stats;
    coop_shim_report("{\"kind\":\"stats\",\"fps\":%.2f,\"received_fps\":%.2f,\"decoded_fps\":%.2f,\"frames\":%u,"
                     "\"dropped\":%u,\"submitted\":%u,\"reassembly_ms\":%u,\"submit_ms\":%u,\"host_10us\":%u,"
                     "\"rtt_ms\":%u,\"rtt_variance_ms\":%u,\"kbps\":%u}",
                     (double) s->totalFps, (double) s->receivedFps, (double) s->decodedFps, s->totalFrames,
                     s->networkDroppedFrames, s->submittedFrames, s->totalReassemblyTime, s->totalSubmitTime,
                     s->totalCaptureLatency, s->rtt, s->rttVariance,
                     s->currentBitrateKbps / 1000);     /* bits a second, despite its name */
    return true;
}

/* No window, no cursor: SDL input is the application's, and reaches a provider as events. */
void app_ui_close(app_ui_t *ui) { (void) ui; }

void app_set_mouse_grab(app_input_t *input, bool grab) {
    (void) input;
    (void) grab;
}

#if FEATURE_INPUT_EVMOUSE
void session_evmouse_wait_ready(session_evmouse_t *mouse) { (void) mouse; }
#endif

void streaming_notice_show(const char *message) {
    char text[REPORT_MAX - 64];
    if (message == NULL) {
        coop_shim_report("{\"kind\":\"notice\",\"text\":\"\"}");
    } else {
        /* Fixed strings of ours (session_connnection.c): plain text without quotes or controls. */
        snprintf(text, sizeof(text), "%s", message);
        coop_shim_report("{\"kind\":\"notice\",\"text\":\"%s\"}", text);
    }
}

/* ---- controllers: feedback goes to the application, which has the devices ---- */

short app_input_gamepads_mask(app_input_t *input) {
    (void) input;
    return (short) shim_pad_mask;
}

void app_input_gamepad_rumble(app_input_t *input, unsigned short controllerNumber, unsigned short lowFreqMotor,
                              unsigned short highFreqMotor) {
    (void) input;
    coop_shim_report("{\"kind\":\"rumble\",\"pad\":%u,\"low\":%u,\"high\":%u}", controllerNumber, lowFreqMotor,
                     highFreqMotor);
}

void app_input_gamepad_rumble_triggers(app_input_t *input, unsigned short controllerNumber, unsigned short leftTrigger,
                                       unsigned short rightTrigger) {
    (void) input;
    coop_shim_report("{\"kind\":\"trigger_rumble\",\"pad\":%u,\"left\":%u,\"right\":%u}", controllerNumber,
                     leftTrigger, rightTrigger);
}

void app_input_gamepad_set_motion_event_state(app_input_t *input, unsigned short controllerNumber, uint8_t motionType,
                                              uint16_t reportRateHz) {
    (void) input;
    coop_shim_report("{\"kind\":\"motion\",\"pad\":%u,\"sensor\":%u,\"rate\":%u}", controllerNumber, motionType,
                     reportRateHz);
}

void app_input_gamepad_set_controller_led(app_input_t *input, unsigned short controllerNumber, uint8_t r, uint8_t g,
                                          uint8_t b) {
    (void) input;
    coop_shim_report("{\"kind\":\"led\",\"pad\":%u,\"r\":%u,\"g\":%u,\"b\":%u}", controllerNumber, r, g, b);
}

/* ---- SS4S: the player is the viewer ---- */

SS4S_Player *SS4S_PlayerOpen() { return (SS4S_Player *) &player_token; }

void SS4S_PlayerClose(SS4S_Player *player) { (void) player; }

void SS4S_PlayerSetWaitAudioVideoReady(SS4S_Player *player, bool value) {
    (void) player;
    (void) value;
}

void SS4S_PlayerSetViewportSize(SS4S_Player *player, int width, int height) {
    (void) player;
    (void) width;
    (void) height;
}

void SS4S_PlayerSetUserdata(SS4S_Player *player, void *userdata) {
    (void) player;
    (void) userdata;
}

bool SS4S_PlayerGetVideoLatency(SS4S_Player *player, int avgIntervalUs, int *latencyUs) {
    (void) player;
    (void) avgIntervalUs;
    (void) latencyUs;
    return false;
}

const char *SS4S_ModuleInfoGetName(const SS4S_ModuleInfo *info) {
    (void) info;
    return "plugin viewer";
}

SS4S_VideoOpenResult SS4S_PlayerVideoOpen(SS4S_Player *player, const SS4S_VideoInfo *info) {
    (void) player;
    return info->codec == SS4S_VIDEO_H265 ? SS4S_VIDEO_OPEN_OK : SS4S_VIDEO_OPEN_UNSUPPORTED_CODEC;
}

SS4S_VideoFeedResult SS4S_PlayerVideoFeed(SS4S_Player *player, const unsigned char *data, size_t size,
                                          SS4S_VideoFeedFlags flags) {
    (void) player;
    (void) flags;
    pthread_mutex_lock(&lock);
    if (!joined) {
        /* CO-OP NEVER SHOWS ONE PC. Until the second one is in the picture (coop_composite_started) the composer fills
         * its half with a copy of the first; the application hides that behind its loading dialog, and this viewer may
         * have none. The first picture out is a joined one that needs nothing before it. */
        if (!coop_composite_started()) {
            pthread_mutex_unlock(&lock);
            return SS4S_VIDEO_FEED_OK;
        }
        if (!starts_chain(data, size)) {
            pthread_mutex_unlock(&lock);
            return SS4S_VIDEO_FEED_REQUEST_KEYFRAME;
        }
        joined = true;
    }
    if (picture_count == PICTURES) {
        /* Everything but the picture on loan is now undecodable without what is about to be dropped. */
        picture_count = 1;
        chain_broken = true;
        want_keyframe();
    }
    const bool stored = store(&pictures[(picture_head + picture_count) % PICTURES], data, size);
    if (stored) {
        picture_count++;
        pthread_cond_signal(&wake);
    }
    if (ask_until_us != 0 && (starts_chain(data, size) || now_us() >= ask_until_us)) {
        ask_until_us = 0;
    }
    const bool ask = ask_until_us != 0;
    pthread_mutex_unlock(&lock);
    if (!stored) {
        return SS4S_VIDEO_FEED_ERROR;
    }
    return ask ? SS4S_VIDEO_FEED_REQUEST_KEYFRAME : SS4S_VIDEO_FEED_OK;
}

bool SS4S_PlayerVideoSetHDRInfo(SS4S_Player *player, const SS4S_VideoHDRInfo *info) {
    (void) player;
    if (info == NULL) {
        coop_shim_report("{\"kind\":\"hdr\",\"enabled\":false}");
        return true;
    }
    /* The units of moonlight-common-c's SS_HDR_METADATA, as the host sent it: SS4S counts the peak in 0.0001 cd/m2. */
    coop_shim_report("{\"kind\":\"hdr\",\"enabled\":true,\"metadata\":{\"red_x\":%d,\"red_y\":%d,\"green_x\":%d,"
                     "\"green_y\":%d,\"blue_x\":%d,\"blue_y\":%d,\"white_x\":%d,\"white_y\":%d,\"max_luminance\":%d,"
                     "\"min_luminance\":%d,\"max_cll\":%d,\"max_fall\":%d}}",
                     info->displayPrimariesX.r, info->displayPrimariesY.r, info->displayPrimariesX.g,
                     info->displayPrimariesY.g, info->displayPrimariesX.b, info->displayPrimariesY.b,
                     info->whitePointX, info->whitePointY, info->maxDisplayMasteringLuminance / 10000,
                     info->minDisplayMasteringLuminance, info->maxContentLightLevel, info->maxPicAverageLightLevel);
    return true;
}

bool SS4S_PlayerVideoSetDisplayArea(SS4S_Player *player, const SS4S_VideoRect *src, const SS4S_VideoRect *dst) {
    (void) player;
    (void) src;
    (void) dst;
    return false;
}

bool SS4S_PlayerVideoClose(SS4S_Player *player) {
    (void) player;
    return true;
}

void SS4S_SetAudioDevice(const char *device) { (void) device; }

SS4S_AudioCodec SS4S_GetAudioPreferredCodecs(const SS4S_AudioInfo *info) {
    (void) info;
    return SS4S_AUDIO_PCM_S16LE;
}

/* Without a clock or a pull callback the co-op mixer runs its own pump and feeds blocks, which is what the stream I/O
 * table takes. */
bool SS4S_AudioHasClock(void) { return false; }

bool SS4S_AudioHasPull(void) { return false; }

SS4S_AudioOpenResult SS4S_PlayerAudioOpenPull(SS4S_Player *player, const SS4S_AudioInfo *info,
                                              SS4S_AudioPullRenderFunction render, void *context) {
    (void) player;
    (void) info;
    (void) render;
    (void) context;
    return SS4S_AUDIO_OPEN_ERROR;
}

SS4S_AudioOpenResult SS4S_PlayerAudioOpen(SS4S_Player *player, const SS4S_AudioInfo *info) {
    (void) player;
    if (info->codec != SS4S_AUDIO_PCM_S16LE) {
        return SS4S_AUDIO_OPEN_UNSUPPORTED_CODEC;
    }
    pthread_mutex_lock(&lock);
    pcm_rate = info->sampleRate;
    pcm_channels = info->numOfChannels;
    pthread_mutex_unlock(&lock);
    return SS4S_AUDIO_OPEN_OK;
}

SS4S_AudioFeedResult SS4S_PlayerAudioFeed(SS4S_Player *player, const unsigned char *data, size_t size) {
    (void) player;
    pthread_mutex_lock(&lock);
    if (block_count == BLOCKS) {
        pthread_mutex_unlock(&lock);
        return SS4S_AUDIO_FEED_OVERFLOW;
    }
    const bool stored = store(&blocks[(block_head + block_count) % BLOCKS], data, size);
    if (stored) {
        block_count++;
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
    return stored ? SS4S_AUDIO_FEED_OK : SS4S_AUDIO_FEED_ERROR;
}

bool SS4S_PlayerAudioGetClock(SS4S_Player *player, SS4S_AudioClock *clock) {
    (void) player;
    memset(clock, 0, sizeof(*clock));
    return false;
}

bool SS4S_PlayerAudioClose(SS4S_Player *player) {
    (void) player;
    return true;
}
